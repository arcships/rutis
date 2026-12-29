#pragma once
struct Counters {
    unsigned size=sizeof(Counters),faults=0;
    size_t peak_ws,ws,peak_paged,paged,peak_nonpaged,nonpaged,commit,peak_commit,private_bytes;
};
#define SYS(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
SYS(GetCurrentProcess) void* process();
SYS(GetProcessTimes) int times_of(void*,uint64_t*,uint64_t*,uint64_t*,uint64_t*);
SYS(K32GetProcessMemoryInfo) int memory_of(void*,Counters*,unsigned);
#undef SYS

static double cpu_ms() {
    uint64_t a,b,k,u;
    if (!times_of(process(),&a,&b,&k,&u)) throw std::runtime_error("CPU counters unavailable");
    return (k+u)*.0001;
}
static double elapsed(Clock::time_point t) {
    return std::chrono::duration<double,std::milli>(Clock::now()-t).count();
}
template<class Ready> static void until(Core& core,Ready ready) {
    auto deadline=Clock::now()+6s;
    while (!ready()) {
        core.poll();
        if (Clock::now()>deadline) throw std::runtime_error("lifecycle stalled");
        std::this_thread::yield();
    }
}
