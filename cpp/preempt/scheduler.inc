// Windows x64 scheduler for the asynchronous FTLC variant.
extern "C" void* __ftl_rutis_register(void(*)(),int(*)(int),int(*)(long));
extern "C" void __ftl_rutis_request(void*);
extern "C" void __ftl_rutis_bind(void*);

#define TIMER_SYS(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
TIMER_SYS(CreateWaitableTimerExW) void* scheduler_timer(void*,void*,unsigned,unsigned);
TIMER_SYS(SetWaitableTimer) int scheduler_arm(void*,const long long*,int,void*,void*,int);
TIMER_SYS(WaitForSingleObject) unsigned scheduler_wait(void*,unsigned);
TIMER_SYS(CloseHandle) int scheduler_close(void*);
#undef TIMER_SYS

namespace rutis::detail {
namespace {
std::atomic_uint64_t interrupts{0},steals{0},migrations{0},compensations{0},lock_waits{0};
constexpr unsigned base_workers=RUTIS_FIBER_WORKERS;
constexpr unsigned capacity=base_workers+RUTIS_SPARES;
static_assert(RUTIS_SPARES>=0 && RUTIS_SPARES<=64);

// A register trampoline is thread-affine until its return to application
// code. Do not allocate, take locks, throw or cancel inside an interrupt.
void interrupt() {
    auto* f=current;
    if (!f) return;
    ++interrupts;
    ++f->pins;
    suspend();
    --f->pins;
}
// FTLC mutexes use this hook. The owner's lock always remains on
// its native thread. Waiters sleep on their fiber instead of in a futex.
int mutex_gate(int change) {
    auto* f=current;
    if (!f || !f->managed) return 0;
    if (change>0) ++f->pins;
    else if (change<0) { if (f->pins) --f->pins; }
    else {
        ++lock_waits;
        f->timeout=Clock::now()+250us;
        f->cooling=true;
        ++parked;
        suspend();
    }
    return 1;
}
int sleep_ns(long ns) {
    auto* f=current;
    if (!f || !f->managed || ns<=0) return 0;
    auto now=Clock::now();
    auto delay=std::chrono::nanoseconds(ns);
    f->timeout=delay>=Clock::time_point::max()-now ? Clock::time_point::max() : now+delay;
    f->sleeping=true;
    ++parked;
    suspend();
    --parked;
    f->sleeping=false;
    return 1;
}
struct Lane {
#ifdef RUTIS_FTLC_LEARN
    ImportWatch imports;
#endif
    std::deque<Fiber*> ready;
    std::deque<Cleanup> jobs;
    void* registration=nullptr;
    Clock::time_point since;
    Clock::time_point retry;
    bool running=false,blocked=false;
#ifdef RUTIS_FTLC_AUTO
    uint64_t checked=0;
    Clock::time_point check_at=Clock::time_point::max();
#endif
};
} // namespace

struct Workers::State {
    // Serialise only queue operations and lane registration. A running
    // stack becomes visible to a thief *after* SwitchToFiber returns.
    std::mutex mutex;
    std::condition_variable watch;
    Lane lanes[capacity];
    unsigned started=0,running=0,blocked=0,cursor=0;
    bool closing=false;
    void* entry=export_address(module_handle(nullptr),"rutis_fiber_entry");

    void signal() {
        auto& b=bell();
        std::lock_guard lock(b.mutex);
        ++b.version;
        b.changed.notify_all();
    }
    void start(const std::shared_ptr<State>& self) {
        auto index=started;
        std::thread worker([s=self,index]{s->run(index);});
        worker.detach();
        if (index>=base_workers) ++compensations;
        ++started;
    }
    bool demand() {
        for (unsigned i=0;i<started;++i) {
            if (!lanes[i].jobs.empty()) return true;
            for (auto* f:lanes[i].ready) if (f->can_move() && f->ready()) return true;
        }
        return false;
    }
    void monitor(const std::shared_ptr<State>& self) {
        // High-resolution one-shot timer. Leave the system timer period alone.
        void* timer=scheduler_timer(nullptr,nullptr,2,0x1F0003);
        std::unique_lock lock(mutex);
        while (!closing) {
            if (!running) watch.wait(lock,[&]{return closing || running;});
            if (closing) break;
            lock.unlock();
            long long due=-5000; // relative, in units of 100 ns
            if (!timer || !scheduler_arm(timer,&due,0,nullptr,nullptr,0) || scheduler_wait(timer,20))
                std::this_thread::sleep_for(1ms);
            lock.lock();
            if (closing) break;
            auto now=Clock::now();
            bool changed=false;
            for (unsigned i=0;i<started;++i) {
                auto& lane=lanes[i];
                if (!lane.running || now-lane.since<std::chrono::microseconds(RUTIS_QUANTUM_US)) continue;
#ifdef RUTIS_FTLC_LEARN
                lane.imports.observe(now);
#endif
                if (!lane.blocked || now>=lane.retry) {
                    __ftl_rutis_request(lane.registration);
                    lane.retry=now+8ms;
                }
                if (!lane.blocked && now-lane.since>=6ms) {
                    lane.blocked=true;
                    ++blocked;
                    changed=true;
                }
            }
            if (blocked && started<capacity && started<base_workers+blocked && running>=started && demand()) {
                try { start(self); }
                catch (...) { continue; } // allocation pressure: retry on the next tick
            }
            if (changed) signal();
        }
        lock.unlock();
        if (timer) scheduler_close(timer);
    }
    void run(unsigned id) {
        root=convert_thread(nullptr,1);
        auto& local=lanes[id];
#ifdef RUTIS_FTLC_LEARN
        import_watch=&local.imports;
#endif
        auto& b=bell();
        Fiber* spare=nullptr;
        unsigned admitted=0;
        std::unique_lock lock(mutex);
#ifdef RUTIS_FTLC_AUTO
        if (root) __ftl_rutis_install(async_io,async_position);
#ifdef RUTIS_FTLC_EXTENDED
        if (root) __ftl_rutis_extend(extended_io);
#endif
#endif
        if (root) local.registration=__ftl_rutis_register(interrupt,mutex_gate,sleep_ns);
        for (;;) {
            auto version=b.version.load();
            auto until=Clock::time_point::max();
            Fiber* next=nullptr;
            Cleanup job;
            bool permitted=running-blocked<base_workers;
            auto choose=[&](unsigned victim) {
                auto& queue=lanes[victim].ready;
                auto count=queue.size();
                if (!count) return;
#ifdef RUTIS_FTLC_AUTO
                // An all-I/O queue cannot change readiness between completion,
                // cancellation, publication or the earliest socket deadline.
                auto& lane=lanes[victim];
                auto epoch=io_epoch.load();
                if (lane.checked==epoch && (lane.check_at==Clock::time_point::max() || Clock::now()<lane.check_at)) {
                    until=std::min(until,lane.check_at);
                    return;
                }
                lane.checked=0;
                bool all_io=true;
                auto deadline=Clock::time_point::max();
#endif
                while (count--) {
                    auto* f=queue.front();
                    queue.pop_front();
#ifdef RUTIS_FTLC_AUTO
                    if (!f->io || (victim!=id && (!root || !permitted || !f->can_move()))) all_io=false;
                    deadline=std::min(deadline,f->timeout);
#endif
                    if (victim==id || (root && permitted && f->can_move())) {
                        if (f->ready()) {
                            if (victim!=id) { ++steals; ++migrations; }
                            next=f;
                            admitted=0;
                            return;
                        }
                        until=std::min(until,f->timeout);
                    }
                    queue.push_back(f);
                }
#ifdef RUTIS_FTLC_AUTO
                if (all_io) {lane.checked=epoch;lane.check_at=deadline;}
#endif
            };
            auto resume=[&] {
                choose(id);
                if (permitted && root)
                    for (unsigned k=1;k<started && !next;++k) choose((id+k)%started);
            };
            if (admitted>=4) resume();
            if (!next && permitted) {
                for (unsigned k=0;k<started;++k) {
                    auto& queue=lanes[(id+k)%started].jobs;
                    if (queue.empty()) continue;
                    if (k) ++steals;
#ifdef RUTIS_FTLC_ADAPTIVE
                    --queued_jobs;
#endif
                    job=std::move(queue.front());
                    queue.pop_front();
                    ++admitted;
                    break;
                }
            }
            if (!job && !next && admitted<4) resume();
            if (!next && !job) {
                if (closing && local.ready.empty() && local.jobs.empty()) break;
                lock.unlock();
                {
                    std::unique_lock sleep(b.mutex);
                    auto changed=[&]{return b.version.load()!=version;};
                    if (until==Clock::time_point::max()) b.changed.wait(sleep,changed);
                    else b.changed.wait_until(sleep,until,changed);
                }
                lock.lock();
                continue;
            }
            local.running=true;
            local.since=Clock::now();
            if (!running++) watch.notify_one();
            lock.unlock();
            if (job && root) {
                if (!spare) {
                    spare=new Fiber;
                    spare->stack=make_fiber(16384,1024*1024,1,entry,spare);
                    if (!spare->stack) { delete spare; spare=nullptr; }
                    else ++created;
                }
                if (spare) {
                    next=spare;
                    spare=nullptr;
                    next->job=std::move(job);
                    next->noticed_cancel=false;
                    next->pins=0;
                }
            }
            if (next) {
                if (next->cooling) { --parked; next->cooling=false; }
                current=next;
                next->budget=next->stride=1;
                auto start=Clock::now();
                next->sample=start;
                next->deadline=start+std::chrono::microseconds(RUTIS_QUANTUM_US);
                __ftl_rutis_bind(next->frame);
                switch_fiber(next->stack);
                __ftl_rutis_bind(nullptr);
                current=nullptr;
                if (next->job && !next->wait && !next->cooling && !next->sleeping
#ifdef RUTIS_FTLC_AUTO
                    && !next->io
#endif
                ) {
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
                if (!next->job) {
                    if (!spare) spare=next;
                    else {destroy_fiber(next->stack); delete next;}
                    next=nullptr;
                }
            } else job(); // native fallback if the OS cannot create a fiber
            lock.lock();
            --running;
            local.running=false;
            if (local.blocked) { --blocked; local.blocked=false; }
            if (next) {
                local.ready.push_back(next);
#ifdef RUTIS_FTLC_AUTO
                local.checked=0;
#endif
            }
            if (started>1 && ((next && next->can_move()) || closing || started>base_workers)) signal();
        }
#ifdef RUTIS_FTLC_LEARN
        import_watch=nullptr;
#endif
        local.registration=nullptr;
        lock.unlock();
        if (spare) {destroy_fiber(spare->stack);delete spare;}
        if (root) leave_fiber();
        root=nullptr;
    }
};
Workers::Workers() : state(std::make_shared<State>()) {
    if (!state->entry) throw std::runtime_error("FTLC fiber entry unavailable");
}
Workers::~Workers() {
    { std::lock_guard lock(state->mutex); state->closing=true; }
    state->watch.notify_all();
    state->signal();
}
void Workers::submit(Cleanup job) {
    {
        std::lock_guard lock(state->mutex);
        if (!state->started) {
            std::thread monitor([s=state]{s->monitor(s);});
            monitor.detach();
        }
        if (state->started<base_workers) state->start(state);
        auto& lane=state->lanes[state->cursor++%state->started];
        lane.jobs.push_back(std::move(job));
#ifdef RUTIS_FTLC_ADAPTIVE
        ++queued_jobs;
#endif
    }
    state->signal();
}
} // namespace rutis::detail
extern "C" unsigned long long rutis_interrupts() {return rutis::detail::interrupts.load();}
extern "C" unsigned long long rutis_steals() {return rutis::detail::steals.load();}
extern "C" unsigned long long rutis_migrations() {return rutis::detail::migrations.load();}
extern "C" unsigned long long rutis_compensations() {return rutis::detail::compensations.load();}
extern "C" unsigned long long rutis_lock_waits() {return rutis::detail::lock_waits.load();}
