#include <rutis/core.hpp>
#include <cstdio>
#include <mutex>
#include <thread>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(AcquireSRWLockExclusive) void acquire_lock(void**);
WIN(ReleaseSRWLockExclusive) void release_lock(void**);
WIN(GetCurrentThreadId) unsigned native_tid();
#undef WIN
extern "C" unsigned rutis_debug_lane();
extern "C" unsigned long long rutis_migrations();
extern "C" unsigned long long rutis_compensations();
extern "C" unsigned long long rutis_steals();

static void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> static void until(Core& core,F test) {
    auto limit=Clock::now()+3s;
    while (!test()) {
        core.poll();
        require(Clock::now()<limit,"migration timed out");
        std::this_thread::yield();
    }
}
static thread_local unsigned local_value=0;
__attribute__((noinline)) static void touch_tls(unsigned v) {local_value=v;}
static void run() {
    std::atomic_bool blocked{false},release{false};
    std::atomic_uint started{0},finished{0},from{0},to{0},resumed{0},violation{0};
    std::mutex mutex;
    void* srw=nullptr;
    acquire_lock(&srw);
    Core core;
    std::vector<Plugin> plugins;
    for (int k=0;k<4;++k) {
        plugins.push_back({"task"+std::to_string(k),"1",{},[&,k](Context,const Json&) {
            auto before=rutis_debug_lane();
            if (k==0) {
                try { throw std::runtime_error("saved exception"); }
                catch (...) {
                    from=before;
                    ++started;
                    while (!blocked.load()) {}
                    to=rutis_debug_lane();
                    try { throw; }
                    catch (const std::runtime_error& e) {
                        require(std::string(e.what())=="saved exception","bad rethrow");
                        ++resumed;
                    }
                }
            } else {
                if (k==1) mutex.lock();
                if (k==2) touch_tls(before);
                if (k==3) require(native_tid()==before,"bad native identity");
                ++started;
                while (!release.load()) {
                    if (before!=rutis_debug_lane()) ++violation;
                }
                if (k==1) mutex.unlock();
                if (k==2 && local_value!=before) ++violation;
                if (rutis_debug_lane()!=before) ++violation;
            }
            ++finished;
        }});
    }
    core.reconcile_async(plugins);
    until(core,[&]{return started.load()==4;});
    plugins.push_back({"block","1",{},[&](Context,const Json&){
        blocked=true;
        acquire_lock(&srw);
        release_lock(&srw);
        ++finished;
    }});
    auto start=Clock::now();
    core.reconcile_async(plugins);
    until(core,[&]{return resumed.load()!=0;});
    auto ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    std::this_thread::sleep_for(10ms);
    release=true;
    release_lock(&srw);
    until(core,[&]{return finished.load()==5;});
    core.shutdown();
    require(from.load()!=to.load() && rutis_migrations()==1 && rutis_steals() && rutis_compensations()==1,
            "wrong migration count");
    require(!violation.load() && core.take_errors().empty() && mutex.try_lock(),"affinity lost");
    mutex.unlock();
    std::printf("PASS migrated %u -> %u in %.3f ms, rethrow, mutex, TLS and foreign access pinned\n",
                from.load(),to.load(),ms);
}
int main() {
    try { run(); }
    catch (const std::exception& e) { std::fprintf(stderr,"%s, migrations=%llu\n",e.what(),rutis_migrations()); return 1; }
}
