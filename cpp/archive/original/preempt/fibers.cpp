#include "../src/native.hpp"
#include <algorithm>
#include <cstdio>

#ifndef RUTIS_FTLC_FIBERS
#error Use cpp/preempt/build.py with the Rutis FTLC frontend
#endif
#ifndef RUTIS_FIBER_WORKERS
#define RUTIS_FIBER_WORKERS 4
#endif
#ifndef RUTIS_QUANTUM_US
#define RUTIS_QUANTUM_US 250
#endif
static_assert(RUTIS_FIBER_WORKERS>0 && RUTIS_FIBER_WORKERS<=64 && RUTIS_QUANTUM_US>0);

#define SYS(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
SYS(ConvertThreadToFiberEx) void* convert_thread(void*,unsigned);
SYS(ConvertFiberToThread) int leave_fiber();
SYS(CreateFiberEx) void* make_fiber(size_t,size_t,unsigned,void*,void*);
SYS(SwitchToFiber) void switch_fiber(void*);
SYS(DeleteFiber) void destroy_fiber(void*);
SYS(GetModuleHandleA) void* module_handle(const char*);
SYS(GetProcAddress) void* export_address(void*,const char*);
#undef SYS

// A compiler intrinsic. FTLC's exception storage is per OS thread.
extern "C" void* rutis_ftlc_eh_slot(int);
namespace rutis::detail {
namespace {
using Clock=std::chrono::steady_clock;
using namespace std::chrono_literals;
#ifndef RUTIS_FTLC_ASYNC
struct ExceptionState {
    int active=0,type=0,handled=0,parked=0;
    void *object=nullptr,*handler=nullptr;
    void exchange() {
        std::swap(active,*static_cast<int*>(rutis_ftlc_eh_slot(0)));
        std::swap(object,*static_cast<void**>(rutis_ftlc_eh_slot(1)));
        std::swap(type,*static_cast<int*>(rutis_ftlc_eh_slot(2)));
        std::swap(handler,*static_cast<void**>(rutis_ftlc_eh_slot(3)));
        std::swap(handled,*static_cast<int*>(rutis_ftlc_eh_slot(4)));
        std::swap(parked,*static_cast<int*>(rutis_ftlc_eh_slot(5)));
    }
};
#endif
struct Fiber {
    void* stack=nullptr;
    Cleanup job;
    const std::atomic_bool *cancel=nullptr,*wait=nullptr,*closed=nullptr;
    Clock::time_point timeout=Clock::time_point::max(),deadline;
    Clock::time_point sample;
    unsigned budget=1, stride=1, percent=0;
    bool cooling=false, noticed_cancel=false;
    bool cancelling=false;
#ifdef RUTIS_FTLC_ASYNC
    bool managed=false,sleeping=false;
    unsigned pins=0;
#ifdef RUTIS_FTLC_AUTO
    uint64_t frame[7]{};
    bool can_move() const { return managed && !pins && !frame[6]; }
    const std::atomic_bool* io=nullptr;
    bool interruptible=false;
#else
    bool migratable=false;
    bool can_move() const { return migratable && !pins; }
    uint64_t frame[6]{};
#endif
#else
    ExceptionState exceptions;
#endif
    bool ready() const {
#ifdef RUTIS_FTLC_ASYNC
#ifdef RUTIS_FTLC_AUTO
        if (io) return io->load() || (interruptible && cancel && cancel->load()) || Clock::now()>=timeout;
#endif
        if (sleeping) return Clock::now()>=timeout;
#endif
        if (cooling) return (cancel && !noticed_cancel && cancel->load()) || Clock::now()>=timeout;
        return !wait || wait->load() || closed->load() || Clock::now()>=timeout;
    }
};
thread_local Fiber* current=nullptr;
thread_local void* root=nullptr;

// A mailbox reply may wake a parked consumer belonging to another core.
struct Bell {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic_uint64_t version{0};
};
Bell& bell() {
    static auto* event=new Bell;
    return *event;
}
std::atomic_uint64_t yields{0},parks{0},created{0},parked{0};
__attribute__((noinline)) void suspend() {
#ifdef RUTIS_FTLC_ASYNC
    switch_fiber(root);
#else
    auto* f=current;
    f->exceptions.exchange();
    switch_fiber(root);
    f->exceptions.exchange();
#endif
}
void checkpoint(bool unwind) {
    auto* f=current;
    if (!f || --f->budget) return;
    // Keep cheap loops on the countdown path. Expensive iterations need a
    // clock check more often to avoid multiplying their cost by 1024.
    auto now=Clock::now();
    auto gap=now-f->sample;
    f->sample=now;
    if (gap>25us) f->stride=1;
    else if (gap<5us && f->stride<1024) f->stride*=2;
    f->budget=f->stride;
    if (now>=f->deadline) {
        ++yields;
        suspend();
    }
    if (unwind && f->cancel && f->cancel->load() && !f->cancelling && !std::uncaught_exceptions()) {
        f->cancelling=true;
        throw std::runtime_error("plugin cancelled");
    }
}
} // namespace
bool on_fiber() { return current!=nullptr; }
__attribute__((noinline)) void fiber_configure(const std::atomic_bool* flag,const Plugin* plugin) {
    if (!current) return;
    current->cancel=flag;
    current->percent=plugin ? plugin->native_cpu_percent : 0;
#ifdef RUTIS_FTLC_ASYNC
    // Disposers have no cancellation token, but still use the lock hooks.
    current->managed=plugin!=nullptr;
#ifdef RUTIS_FTLC_AUTO
    current->frame[6]=0;
#else
    current->migratable=plugin && plugin->native_migratable;
#endif
#endif
}
void fiber_wake() {
    if (!parked.load()) return;
    auto& b=bell();
    std::lock_guard lock(b.mutex);
    ++b.version;
    b.changed.notify_all();
}
bool fiber_await(const std::atomic_bool& done,const std::atomic_bool& closed,
                 std::chrono::milliseconds timeout) {
    auto* f=current;
    f->wait=&done;
    f->closed=&closed;
    f->timeout=timeout.count() ? Clock::now()+timeout : Clock::time_point::max();
    ++parked;
    if (!f->ready()) {
        ++parks;
        suspend();
    }
    --parked;
    f->wait=f->closed=nullptr;
    if (done.load()) return true;
    if (closed.load()) throw std::runtime_error("plugin context expired");
    return false;
}
} // namespace rutis::detail

#ifdef RUTIS_FTLC_AUTO
extern "C" __attribute__((noinline)) void rutis_ftlc_auto_poll() noexcept { rutis::detail::checkpoint(false); }
#include "io.inc"
#ifdef RUTIS_FTLC_EXTENDED
#include "extended.inc"
#endif
#endif
extern "C" void rutis_ftlc_poll() noexcept { rutis::detail::checkpoint(false); }
extern "C" void rutis_ftlc_poll_cancel() { rutis::detail::checkpoint(true); }
extern "C" unsigned long long rutis_preemptions() { return rutis::detail::yields.load(); }
extern "C" unsigned long long rutis_parks() { return rutis::detail::parks.load(); }
extern "C" unsigned long long rutis_fibers_created() { return rutis::detail::created.load(); }

// Enter through FTLC's Win64 callback thunk. The actual scheduler and plugin
// bodies use FTLC's internal calling convention on both sides of the switch.
extern "C" __attribute__((export_name("rutis_fiber_entry"))) void rutis_fiber_entry(void* payload) {
    using namespace rutis::detail;
    // A fiber can be recycled by a different worker after migrating. Never
    // keep the address of the original worker's TLS across this loop.
    auto* f=static_cast<Fiber*>(payload);
    for (;;) {
        f->job();
        f->job={};
        f->cancel=nullptr;
        f->cancelling=false;
        suspend();
    }
}

#ifdef RUTIS_FTLC_ASYNC
#include "scheduler.inc"
#else
namespace rutis::detail {
struct Workers::State {
    std::mutex mutex;
    std::deque<Cleanup> jobs;
    bool closing=false;
    std::condition_variable available;
    unsigned started=0,idle=0;
    void* entry=export_address(module_handle(nullptr),"rutis_fiber_entry");

    // Only fresh jobs may move between lanes. A suspended stack never
    // migrates, so a continuation sees the same native thread and TLS.
    void run() {
        root=convert_thread(nullptr,1);
        if (!root) { fallback(); return; }
        std::deque<Fiber*> ready;
        Fiber* spare=nullptr;
        auto& b=bell();
        unsigned admitted=0;
        for (;;) {
            auto version=b.version.load();
            Fiber* next=nullptr;
            auto until=Clock::time_point::max();
            auto choose=[&] {
                auto count=ready.size();
                while (count--) {
                    auto f=ready.front();
                    ready.pop_front();
                    if (f->ready()) { next=f; admitted=0; return; }
                    until=std::min(until,f->timeout);
                    ready.push_back(f);
                }
            };
            if (admitted>=4) choose();
            Cleanup job;
            if (!next) {
                std::unique_lock lock(mutex);
                if (ready.empty() && jobs.empty() && !closing) {
                    ++idle;
                    available.wait(lock,[&]{return closing || !jobs.empty();});
                    --idle;
                }
                if (!jobs.empty()) {
                    job=std::move(jobs.front());
                    jobs.pop_front();
                } else if (closing && ready.empty()) break;
            }
            if (job) {
                ++admitted;
                if (!spare) {
                    spare=new Fiber;
                    spare->stack=make_fiber(16384,1024*1024,1,entry,spare);
                    if (!spare->stack) {
                        delete spare;
                        spare=nullptr;
                        job();
                        continue;
                    }
                    ++created;
                }
                next=spare;
                spare=nullptr;
                next->job=std::move(job);
                next->noticed_cancel=false;
            } else if (!next) choose();
            if (!next) {
                std::unique_lock lock(b.mutex);
                auto notified=[&] {return version!=b.version.load();};
                if (until==Clock::time_point::max()) b.changed.wait(lock,notified);
                else b.changed.wait_until(lock,until,notified);
                continue;
            }
            if (next->cooling) { --parked; next->cooling=false; }
            current=next;
            next->budget=next->stride=1;
            next->sample=Clock::now();
            auto start=next->sample;
            next->deadline=start+std::chrono::microseconds(RUTIS_QUANTUM_US);
            switch_fiber(next->stack);
            current=nullptr;
            if (next->job && !next->wait) {
                unsigned q=next->percent;
                if (next->cancel && next->cancel->load()) {
                    q=next->noticed_cancel ? 1 : 0;
                    next->noticed_cancel=true;
                }
                if (q && q<100) {
                    auto now=Clock::now();
                    next->timeout=now+(now-start)*(100-q)/q;
                    next->cooling=true;
                    ++parked;
                }
            }
            if (next->job) ready.push_back(next);
            else if (!spare) spare=next;
            else {destroy_fiber(next->stack); delete next;}
        }
        if (spare) {destroy_fiber(spare->stack);delete spare;}
        leave_fiber();
        root=nullptr;
    }
    void fallback() {
        std::fputs("rutis: cannot convert native worker to a fiber\n",stderr);
        for (;;) {
            Cleanup job;
            {
                std::unique_lock lock(mutex);
                available.wait(lock,[&]{return closing || !jobs.empty();});
                if (jobs.empty()) return;
                job=std::move(jobs.front());
                jobs.pop_front();
            }
            job();
        }
    }
};
Workers::Workers() : state(std::make_shared<State>()) {
    if (!state->entry) throw std::runtime_error("FTLC fiber entry unavailable");
}
Workers::~Workers() {
    { std::lock_guard lock(state->mutex); state->closing=true; }
    state->available.notify_all();
    fiber_wake();
}
void Workers::submit(Cleanup job) {
    {
        std::lock_guard lock(state->mutex);
        if (state->jobs.size()>=state->idle && state->started<RUTIS_FIBER_WORKERS) {
            std::thread worker([s=state]{s->run();});
            worker.detach();
            ++state->started;
        }
        state->jobs.push_back(std::move(job));
        state->available.notify_one();
    }
    fiber_wake();
}
} // namespace rutis::detail
#endif
