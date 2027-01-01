// Profiles are assigned to named DLL exports by the Win64 writer, including
// separate declarations of the same export. Overflow stays off the lane.
namespace rutis::detail {
namespace {
constexpr unsigned max_imports=1024;
constexpr unsigned promote_after=16, risky=promote_after+1;
constexpr auto slow_limit=2ms;
struct ImportProfile {
    std::atomic_uint state{0};
    std::atomic_uint64_t last_fast{0};
};
ImportProfile profiles[max_imports+1];
std::atomic_uint64_t promoted{0},demoted{0},detected_live{0},slow_calls{0},direct_calls{0};
void quarantine(ImportProfile& p,bool live) {
    if (p.state.exchange(risky)!=risky) {
        ++demoted;
        if (live) ++detected_live;
    }
}
// Only the worker writes the sequence. The monitor needs an identical tag
// across ticks to distinguish one hung call from many calls to one export.
struct ImportWatch {
    std::atomic_uint64_t active{0};
    uint64_t sequence=0,observed=0;
    Clock::time_point since{};
    void observe(Clock::time_point now) {
        auto tag=active.load();
        if (tag!=observed) {observed=tag;since=now;}
        else if (tag && now-since>=slow_limit) {
            quarantine(profiles[tag & 2047],true);
        }
    }
};
thread_local ImportWatch* import_watch=nullptr;

void record_isolated(ImportProfile& p,Clock::time_point finish,Clock::duration elapsed) {
    if (elapsed>=slow_limit) {++slow_calls;quarantine(p,false);return;}
    unsigned state=p.state.load();
    if (state>=promote_after) return;
    // Submission and queue latency must not be attributed to the DLL.
    auto now=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        finish.time_since_epoch()).count());
    auto prev=p.last_fast.exchange(now);
    unsigned next=elapsed>10us ? 0 : prev && now>=prev && now-prev<=5000 ? state+1 : 1;
    if (p.state.compare_exchange_strong(state,next) && next==promote_after) ++promoted;
}

uint64_t learned_import(void* adapter,const void* args,unsigned site) {
    auto* profile=site && site<=max_imports ? profiles+site : nullptr;
    auto input=io_get_error();
    unsigned state=profile ? profile->state.load() : risky;
#ifndef RUTIS_FTLC_GUARDED
    if (state==promote_after && import_watch) {
        auto* watch=import_watch;
        auto start=Clock::now();
        watch->active=(++watch->sequence<<11)|site;
        io_error(input);
        auto value=call_adapter(adapter,args);
        unsigned error=io_get_error();
        watch->active=0;
        ++direct_calls;
        auto finish=Clock::now();
        if (finish-start>=slow_limit) {
            ++slow_calls;
            quarantine(*profile,false);
        }
        // Do not wait for a tight loop's next compiler poll to admit a peer.
        if (queued_jobs.load() && finish>=current->deadline-
                std::chrono::microseconds(RUTIS_QUANTUM_US)+32us) suspend();
        io_error(error);
        return value;
    }
#endif
    uint64_t result=0;
    unsigned output=0;
    bool entered=false;
    try {
        dispatch_foreign([&]{
            entered=true;
            auto saved=io_get_error();
            auto start=Clock::now();
            io_error(input);
            result=call_adapter(adapter,args);
            output=io_get_error();
            auto finish=Clock::now();
            if (profile) record_isolated(*profile,finish,finish-start);
            io_error(saved);
        },false,state>=promote_after);
        ++isolated_calls;
    } catch (...) {
        // There is no generic native cancellation/error return value.
        // Preserve the old submission-failure behavior, never replay a DLL.
        if (entered) std::terminate();
        io_error(input);
        return call_adapter(adapter,args);
    }
    io_error(output);
    return result;
}
}
}
extern "C" uint64_t rutis_import_stat(unsigned n) {
    using namespace rutis::detail;
    switch (n) {
        case 0: return direct_calls.load();
        case 1: return isolated_calls.load();
        case 2: return promoted.load();
        case 3: return demoted.load();
        case 4: return detected_live.load();
        case 5: return handoffs.load();
        case 6: return handoff_parks.load();
        case 7: return slow_calls.load();
        case 8: return ext_count[Failed].load();
        default: return 0;
    }
}
