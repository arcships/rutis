#include <rutis/core.hpp>
#include <cstdio>
#include <mutex>
#include <thread>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(CreateEventW) void* create_event(void*,int,int,void*);
WIN(SetEvent) int set_event(void*);
WIN(WaitForSingleObject) unsigned wait_event(void*,unsigned);
WIN(CloseHandle) int close_event(void*);
WIN(GetCurrentThreadId) unsigned tid();
#undef WIN
extern "C" unsigned long long rutis_steals();
extern "C" unsigned long long rutis_migrations();
extern "C" unsigned long long rutis_compensations();

static void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> static void until(Core& core,F ready) {
    auto end=Clock::now()+2s;
    while (!ready()) {
        core.poll();
        require(Clock::now()<end,"migration timed out");
        std::this_thread::yield();
    }
}
static void run() {
    std::atomic_bool blocked{false},release{false};
    std::atomic_uint started{0},finished{0},from{0},to{0},resumed{0};
    std::mutex mutex;
    void* event=create_event(nullptr,1,0,nullptr);
    require(event!=nullptr,"event creation");
    Core core;
    std::vector<Plugin> plugins;
    for (int k=0;k<3;++k) {
        plugins.push_back({"task"+std::to_string(k),"1",{},[&,k](Context,const Json&) {
            auto id=tid();
            if (k==0) {
                try { throw std::runtime_error("saved exception"); }
                catch (...) {
                    from=id;
                    ++started;
                    while (!blocked.load()) {}
                    to=tid();
                    try { throw; }
                    catch (const std::runtime_error& e) {
                        require(std::string(e.what())=="saved exception","rethrow after migration");
                        ++resumed;
                    }
                }
            } else if (k==1) {
                std::lock_guard held(mutex);
                ++started;
                while (!release.load()) {}
                require(id==tid(),"lock holder migrated");
            } else {
                ++started;
                while (!release.load()) {}
                require(id==tid(),"thread-affine plugin migrated");
            }
            ++finished;
        }});
        plugins.back().native_migratable=k!=2;
    }
    core.reconcile_async(plugins);
    until(core,[&]{return started.load()==3;});
    plugins.push_back({"block","1",{},[&](Context,const Json&){
        blocked=true;
        require(!wait_event(event,5000),"event timeout");
        ++finished;
    }});
    auto start=Clock::now();
    core.reconcile_async(plugins);
    until(core,[&]{return resumed.load()!=0;});
    auto ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    require(from.load()!=to.load(),"expected cross-thread resume");
    require(rutis_migrations()==1 && rutis_steals() && rutis_compensations()==1,"unexpected scheduling counters");
    release=true;
    set_event(event);
    until(core,[&]{return finished.load()==4;});
    core.shutdown();
    close_event(event);
    require(core.take_errors().empty() && mutex.try_lock(),"failed to release lock");
    mutex.unlock();
    std::printf("PASS migrated %u -> %u in %.3f ms, rethrow, mutex pin, default affinity, %llu steals\n",
                from.load(),to.load(),ms,rutis_steals());
}
int main() {
    try { run(); }
    catch (const std::exception& e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
}
