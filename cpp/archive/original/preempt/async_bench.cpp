#include <rutis/core.hpp>
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"
extern "C" uint64_t crunch(std::atomic_bool*,uint64_t*);
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(CreateEventW) void* event_create(void*,int,int,void*);
WIN(WaitForSingleObject) unsigned event_wait(void*,unsigned);
WIN(SetEvent) int event_signal(void*);
WIN(CloseHandle) int event_close(void*);
WIN(AcquireSRWLockExclusive) void acquire(void**);
WIN(ReleaseSRWLockExclusive) void release(void**);
WIN(GetCurrentThreadId) unsigned current_tid();
#undef WIN
#define DB(api) extern "C" __attribute__((import_module("winsqlite3.dll"),import_name(#api)))
DB(sqlite3_open) int db_open(const char*,void**);
DB(sqlite3_close) int db_close(void*);
DB(sqlite3_exec) int db_exec(void*,const char*,void*,void*,void*);
DB(sqlite3_interrupt) void db_interrupt(void*);
#undef DB
#ifdef RUTIS_FTLC_ASYNC
extern "C" unsigned long long rutis_interrupts();
extern "C" unsigned long long rutis_steals();
extern "C" unsigned long long rutis_migrations();
extern "C" unsigned long long rutis_compensations();
extern "C" unsigned long long rutis_lock_waits();
#endif
extern "C" unsigned long long rutis_preemptions();
extern "C" unsigned long long rutis_fibers_created();

static void require(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
// Verify the linear recurrence independently in O(log n).
static uint64_t expected(uint64_t n) {
    uint64_t a=1664525,b=1013904223,x=11;
    while (n) {
        if (n&1) x=a*x+b;
        b*=a+1;
        a*=a;
        n>>=1;
    }
    return x;
}
static void run(const std::string& kind) {
    std::atomic_bool stop{false};
    std::atomic_uint entered{0},finished{0},caller{0},worker{0};
    void* event=event_create(nullptr,1,0,nullptr);
    require(event!=nullptr,"event creation failed");
    std::mutex m;
    void* srw=nullptr;
    void* db=nullptr;
    if (kind=="sqlite") require(db_open(":memory:",&db)==0,"sqlite open");
    if (kind=="mutex") m.lock();
    if (kind=="srw") acquire(&srw);
    Core core;
    std::vector<Plugin> plugins{{"fast","1",{},[&](Context ctx,const Json&) {
        ctx.provide("fast",{{{"ping","sync"}},[&](auto&,auto&)->Json {
            caller=current_tid();
            return 42;
        }});
    }}};
    core.reconcile_async(plugins);
    until(core,[&]{return core.providers().contains("fast");});
    for (int i=0;i<50;++i) require(core.call("fast","ping")==42,"warmup failed");
    const unsigned count=kind=="idle"?0:kind=="events4"?4:kind=="saturated"?5:kind=="storm"?16:1;
    uint64_t iterations[16]{};
    int rc=0;
    for (unsigned i=0;i<count;++i) {
        plugins.push_back({"block"+std::to_string(i),"1",{},[&,i](Context,const Json&) {
            worker=current_tid();
            ++entered;
            if (kind=="compute" || kind=="storm") {
                auto x=crunch(&stop,&iterations[i]);
                require(iterations[i] && expected(iterations[i])==x,"corrupt interrupted computation");
            } else if (kind=="sleep") {
                while (!stop.load()) {
                    auto before=Clock::now();
                    std::this_thread::sleep_for(25ms);
                    require(Clock::now()-before>=25ms,"early timer");
                }
            } else if (kind=="sqlite") {
                rc=db_exec(db,"WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<500000000) SELECT sum(x) FROM n",nullptr,nullptr,nullptr);
            } else if (kind=="mutex") {
                std::lock_guard guard(m);
            } else if (kind=="srw") {
                acquire(&srw);
                release(&srw);
            } else if (kind=="poll") {
                while (!stop.load()) {}
            } else {
                require(!event_wait(event,10000),"event wait expired");
            }
            ++finished;
        }});
    }
    core.reconcile_async(plugins);
    until(core,[&]{return entered.load()==count;});
    Json result=Json::object();
    auto before=Clock::now();
    bool timeout=false;
    auto ping=[&]() {
        try { require(core.call("fast","ping")==42,"invalid service reply"); }
        catch (const std::runtime_error& e) {
            if (std::string(e.what())!="native call timed out") throw;
            timeout=true;
        }
    };
    ping();
    result["first_ms"]=elapsed(before);
    auto cpu=cpu_ms();
    auto t=Clock::now();
    std::this_thread::sleep_for(350ms);
    result["load_cores"]=(cpu_ms()-cpu)/elapsed(t);
    std::vector<double> calls;
    calls.reserve(50000);
    t=Clock::now();
    cpu=cpu_ms();
    while (!timeout && elapsed(t)<400) {
        auto start=Clock::now();
        ping();
        if (!timeout) calls.push_back(elapsed(start)*1000);
    }
    auto wall=elapsed(t);
    result["busy_cores"]=(cpu_ms()-cpu)/wall;
    result["per_s"]=calls.empty()?0.:calls.size()*1000./wall;
    result["calls"]=int(calls.size());
    result["timeout"]=timeout;
    if (!calls.empty()) {
        std::sort(calls.begin(),calls.end());
        result["p50_us"]=calls[(calls.size()-1)/2];
        result["p99_us"]=calls[(calls.size()*99+99)/100-1];
        result["max_us"]=calls.back();
    }
    Counters mem{};
    require(memory_of(process(),&mem,sizeof(mem)),"memory counters unavailable");
    result["ws_mib"]=mem.ws/1048576.;
    result["peak_ws_mib"]=mem.peak_ws/1048576.;
    result["private_mib"]=mem.private_bytes/1048576.;
    result["polls"]=rutis_preemptions();
    result["fibers"]=rutis_fibers_created();
    result["same_thread"]=worker.load()==caller.load();
#ifdef RUTIS_FTLC_ASYNC
    result["interrupts"]=rutis_interrupts();
    result["steals"]=rutis_steals();
    result["migrations"]=rutis_migrations();
    result["spares"]=rutis_compensations();
    result["lock_waits"]=rutis_lock_waits();
#endif
    require(!finished.load(),"blocker returned too soon");
    stop=true;
    if (kind=="mutex") m.unlock();
    if (kind=="srw") release(&srw);
    event_signal(event);
    until(core,[&]{
        if (db) db_interrupt(db);
        return finished.load()==count;
    });
    if (db) require(rc==9 && !db_close(db),"expected SQLITE_INTERRUPT");
    require(core.call("fast","ping")==42,"worker recovery");
    core.shutdown();
    require(core.take_errors().empty(),"plugin failure");
    event_close(event);
    uint64_t total=0;
    for (auto n:iterations) total+=n;
    result["iterations"]=total;
    std::printf("%s\n",result.dump().c_str());
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try { run(argv[1]); }
    catch (const std::exception& e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
}
