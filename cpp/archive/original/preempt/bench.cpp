#include <rutis/core.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
namespace workload {
extern std::atomic<unsigned> entered,workers,destroyed,cleaned;
extern std::atomic_bool escape;
Plugin spinner(int);
Plugin fast();
}
using namespace workload;
#ifdef RUTIS_FTLC_FIBERS
extern "C" unsigned long long rutis_preemptions();
extern "C" unsigned long long rutis_parks();
extern "C" unsigned long long rutis_fibers_created();
#else
unsigned long long rutis_preemptions() {return 0;}
unsigned long long rutis_parks() {return 0;}
unsigned long long rutis_fibers_created() {return 0;}
#endif
#include "metrics.hpp"
static void run(unsigned n,unsigned expected,unsigned quota) {
    Core core;
    std::vector<Plugin> plugins{fast()};
    core.reconcile_async(plugins);
    until(core,[&]{return core.providers().contains("fast");});
    for (int i=0;i<50;++i) if(core.call("fast","ping")!=42) throw std::runtime_error("warmup failed");
    Json report=Json::object();
    if (!n) {
        auto t=Clock::now();
        auto x=core.call("fast","compute",Json::array({123456789,40000000}));
        report["compute_ms"]=elapsed(t);
        report["checksum"]=x;
    }
    for (unsigned i=0;i<n;++i) {
        plugins.push_back(spinner(int(i)));
#ifdef RUTIS_FTLC_FIBERS
        plugins.back().native_cpu_percent=quota;
#endif
    }
    auto t=Clock::now();
    core.reconcile_async(plugins);
    until(core,[&]{return entered.load()>=expected;});
    report["start_ms"]=elapsed(t);
    auto switches=rutis_preemptions();
    // Measure the load without any requests from the owner.
    auto before=cpu_ms();
    t=Clock::now();
    std::this_thread::sleep_for(850ms);
    report["load_cores"]=(cpu_ms()-before)/elapsed(t);
    auto idle_ms=elapsed(t);
    report["preemptions_per_s"]=1000.0*(rutis_preemptions()-switches)/idle_ms;
    std::vector<double> waits;
    waits.reserve(100000);
    t=Clock::now();
    before=cpu_ms();
    bool timeout=false;
    while (elapsed(t)<400) {
        auto submitted=Clock::now();
        try {
            if (core.call("fast","ping")!=42) throw std::runtime_error("bad response");
        } catch (const std::runtime_error& e) {
            if (std::string(e.what())!="native call timed out") throw;
            timeout=true;
            break;
        }
        waits.push_back(elapsed(submitted)*1000);
    }
    double wall=elapsed(t);
    report["active_cores"]=(cpu_ms()-before)/wall;
    report["window_ms"]=wall;
    report["timeout"]=timeout;
    report["calls"]=int(waits.size());
    report["per_s"]=waits.size()*1000.0/wall;
    if (!waits.empty()) {
        std::sort(waits.begin(),waits.end());
        report["p50_us"]=waits[(waits.size()-1)/2];
        report["p95_us"]=waits[(waits.size()*95+99)/100-1];
        report["p99_us"]=waits[(waits.size()*99+99)/100-1];
        report["max_us"]=waits.back();
    }
    Counters mem{};
    if (!memory_of(process(),&mem,sizeof(mem))) throw std::runtime_error("memory counters unavailable");
    report["ws_mib"]=mem.ws/1048576.;
    report["peak_ws_mib"]=mem.peak_ws/1048576.;
    report["private_mib"]=mem.private_bytes/1048576.;
    report["workers"]=workers.load();
    report["entered"]=entered.load();
    report["fibers_created"]=rutis_fibers_created();
    report["parks"]=rutis_parks();
    std::vector<std::shared_ptr<const Core::Completion>> stops;
    t=Clock::now();
    for (unsigned i=0;i<n;++i) stops.push_back(core.dispose("spin"+std::to_string(i)));
#ifndef RUTIS_FTLC_FIBERS
    escape=true;
#endif
    until(core,[&] {
        for (auto& stop:stops) if (!stop->done.load()) return false;
        return true;
    });
    report["dispose_ms"]=elapsed(t);
    report["cleaned"]=cleaned.load();
    report["destructors"]=destroyed.load();
    if (destroyed.load()!=entered.load() || cleaned.load()<expected || core.call("fast","ping")!=42)
        throw std::runtime_error("cleanup mismatch");
    core.shutdown();
    std::printf("%s\n",report.dump().c_str());
}
int main(int argc,char** argv) {
    if (argc!=3 && argc!=4) return 2;
    try { run(std::atoi(argv[1]),std::atoi(argv[2]),argc==4 ? std::atoi(argv[3]) : 0); }
    catch (const std::exception& e) {
        std::fprintf(stderr,"%s, entered=%u destroyed=%u cleaned=%u\n",e.what(),entered.load(),destroyed.load(),cleaned.load());
        return 1;
    }
}
