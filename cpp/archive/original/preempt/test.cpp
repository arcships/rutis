#include <rutis/core.hpp>
#include <cstdio>
#include <thread>
#ifdef RUTIS_FTLC_ASYNC
#include <mutex>
extern "C" unsigned long long rutis_lock_waits();
#endif
using namespace rutis;
using namespace std::chrono_literals;
extern "C" unsigned long long rutis_preemptions();
extern "C" unsigned long long rutis_parks();

namespace {
std::atomic_int entered{0},destroyed{0},cleaned{0},passed{0};
struct Guard { ~Guard(){++destroyed;} };

void stuck(int kind) {
    Guard guard;
    ++entered;
    if (kind==0) for (;;) {}
    if (kind==1) while (true) {}
    if (kind==2) do {} while(true);
    again: goto again;
}
void require(bool value,const char* why) {
    if (!value) throw std::runtime_error(why);
}
template<class Ready> void until(Core& core,Ready ready) {
    auto deadline=std::chrono::steady_clock::now()+3s;
    while (!ready()) {
        core.poll();
        if (std::chrono::steady_clock::now()>deadline)
            throw std::runtime_error("event loop stalled");
        std::this_thread::yield();
    }
}
void run() {
    Core core;
    constexpr int n=12;
    std::vector<Plugin> plugins;
    for (int i=0;i<n;++i) {
        plugins.push_back({"spin"+std::to_string(i),"1",{},[i](Context ctx,const Json&) {
            ctx.effect([]{++cleaned;});
            ctx.provide("hidden"+std::to_string(i),{{{"get","sync"}},[](auto&,auto&){return 0;}});
            if (i==0) {Guard guard; ++entered; for (;;) {}}
            stuck(i%4);
        }});
    }
    core.reconcile_async(plugins);
    until(core,[&]{return entered.load()==n && rutis_preemptions()>=2*n;});
    require(core.providers().empty(),"early publication");
    plugins.push_back({"provider","1",{},[](Context ctx,auto&){
        ctx.provide("answer",{{{"get","sync"}},[](auto&,auto&){return 42;}});
    }});
    plugins.push_back({"consumer","1",{"answer"},[](Context ctx,auto&){
        ctx.timeout(0ms,[]{++passed;});
        ctx.provide("read",{{{"get","sync"}},[ctx](auto&,auto&){return ctx.call("answer","get");}});
    }});
    core.reconcile_async(plugins);
    until(core,[&]{return passed.load() && core.providers().contains("read");});
    require(core.call("read","get")==42,"nested call");
    auto restart=core.restart("provider");
    until(core,[&]{return restart->done && core.providers().contains("read");});
    require(core.call("read","get")==42,"dependent restart");

    // Keep independent active exceptions alive across many context switches.
    for (int i=0;i<3;++i) {
        plugins.push_back({"exception"+std::to_string(i),"1",{},[i](Context,auto&){
            try { throw std::runtime_error(std::to_string(i)); }
            catch (...) {
                auto target=rutis_preemptions()+60;
                while (rutis_preemptions()<target) {}
                try { throw; }
                catch (const std::runtime_error& e) {
                    require(e.what()==std::to_string(i),"exception leaked across fibers");
                    ++passed;
                }
            }
        }});
    }
    core.reconcile_async(plugins);
    until(core,[&]{return passed.load()==5;});
    std::vector<std::shared_ptr<const Core::Completion>> results;
    for (int i=0;i<n;++i) results.push_back(core.dispose("spin"+std::to_string(i)));
    until(core,[&]{return cleaned.load()==n && destroyed.load()==n;});
    until(core,[&]{
        for (auto& result : results) if (!result->done.load()) return false;
        return true;
    });
    for (auto& result : results) require(result->error.empty(),"disposal failed");
    require(core.call("read","get")==42,"service lost during cancellation");
    require(core.take_errors().empty(),"unexpected cleanup error");
    core.shutdown();

    // Test service and timer callbacks separately from stuck startup.
    entered=0; destroyed=0;
    core.reconcile_async({{"server","1",{},[](Context ctx,auto&){
        ctx.provide("server",{{{"work","sync"}},[](auto&,auto&)->Json{stuck(1);return 0;}});
    }},{"timer","1",{},[](Context ctx,auto&){ctx.timeout(0ms,[]{stuck(2);});}},
    {"healthy","1",{},[](Context ctx,auto&){
        ctx.provide("healthy",{{{"get","sync"}},[](auto&,auto&){return 7;}});
    }}});
    until(core,[&]{return core.providers().size()==2;});
    auto call=core.call_async("server","work");
    until(core,[&]{return entered.load()==2;});
    require(core.call("healthy","get")==7,"service or timer pinned worker");
    auto service=core.dispose("server"),timer=core.dispose("timer");
    until(core,[&]{return service->done.load() && timer->done.load();});
    require(call->done.load() && call->error=="plugin cancelled" && destroyed.load()==2,
            "call cancellation or timer unwind failed");
    core.shutdown();
#ifdef RUTIS_FTLC_ASYNC
    // Closing callbacks lose the cancellation token. They still need to
    // park on a contended mutex and release their worker for other calls.
    std::mutex gate;
    std::atomic_bool entered_cleanup{false},released{false};
    Plugin retiring{"retiring","1",{},[&](Context ctx,auto&){
        ctx.effect([&]{
            entered_cleanup=true;
            std::lock_guard lock(gate);
            released=true;
        });
        ctx.provide("retiring",{{{"get","sync"}},[](auto&,auto&){return 1;}});
    }};
#ifndef RUTIS_FTLC_AUTO
    retiring.native_migratable=true;
#endif
    core.reconcile_async({retiring,{"live","1",{},[](Context ctx,auto&){
        ctx.provide("live",{{{"get","sync"}},[](auto&,auto&){return 11;}});
    }}});
    until(core,[&]{return core.providers().size()==2;});
    std::unique_lock lock(gate);
    auto attempts=rutis_lock_waits();
    auto disposed=core.dispose("retiring");
    until(core,[&]{return entered_cleanup && rutis_lock_waits()>attempts;});
    require(!released && core.call("live","get")==11,"cleanup pinned worker");
    lock.unlock();
    until(core,[&]{return disposed->done.load();});
    require(released && disposed->error.empty(),"locked cleanup failed");
    core.shutdown();
#endif
    std::printf("PASS %d startup loops, nested calls, restart, exception TLS, stuck service and timer, %d total destructors, %d cleanups, %llu preemptions, %llu parks\n",
                n,n+destroyed.load(),cleaned.load(),rutis_preemptions(),rutis_parks());
}
}
int main() {
    try { run(); }
    catch (const std::exception& e) {
        std::fprintf(stderr,"%s, entered=%d passed=%d destroyed=%d cleaned=%d switches=%llu parks=%llu\n",
                     e.what(),entered.load(),passed.load(),destroyed.load(),cleaned.load(),rutis_preemptions(),rutis_parks());
        return 1;
    }
}
