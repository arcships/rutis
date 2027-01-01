#include <rutis/core.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"

extern "C" unsigned long long rutis_compensations();
extern "C" unsigned long long rutis_migrations();
#ifdef RUTIS_FTLC_AUTO
extern "C" uint64_t rutis_io_pending();
extern "C" uint64_t rutis_io_submitted();
extern "C" uint64_t rutis_io_cancelled();
extern "C" uint64_t rutis_io_waits();
#endif
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(CreateEventW) void* make_event(void*,int,int,void*);
WIN(WaitForSingleObject) unsigned await_event(void*,unsigned);
WIN(SetEvent) int signal_event(void*);
WIN(CloseHandle) int close_event(void*);
WIN(GetProcessHandleCount) int handles(void*,unsigned*);
WIN(PssCaptureSnapshot) unsigned capture(void*,unsigned,unsigned,void**);
WIN(PssQuerySnapshot) unsigned query(void*,int,void*,unsigned);
WIN(PssFreeSnapshot) unsigned drop(void*,void*);
#undef WIN

static void must(bool ok,const char* text) {
    if (!ok) throw std::runtime_error(text);
}
struct Pair {
    int fd[2]{-1,-1};
    void* event=nullptr;
    void open(bool events) {
        if (events) {
            event=make_event(nullptr,1,0,nullptr);
            must(event!=nullptr,"create event");
        } else must(!socketpair(AF_UNIX,SOCK_STREAM,0,fd),"socketpair");
    }
    void close_all() {
        if (event) close_event(event);
        else { close(fd[0]); close(fd[1]); }
    }
};
static Plugin responder() {
    return {"fast","1",{},[](Context ctx,const Json&) {
        ctx.provide("fast",{{{"ping","sync"}},[](auto&,auto&)->Json {return 42;}});
    }};
}
static void run(unsigned n,bool events,unsigned cycles) {
    std::vector<Pair> peers(n);
    for (auto& p:peers) p.open(events);
    std::atomic_uint entered{0},done{0},errors{0};
    Core core;
    std::vector<Plugin> plugins{responder()};
    core.reconcile_async(plugins);
    until(core,[&]{return core.providers().contains("fast");});
    for (int i=0;i<50;++i) must(core.call("fast","ping")==42,"warmup");
    Json report=Json::object();
    for (unsigned i=0;i<n;++i) {
        plugins.push_back({"io"+std::to_string(i),"1",{},[&,i](Context,const Json&) {
            auto& p=peers[i];
            ++entered;
            for (unsigned k=0;k<cycles;++k) {
                if (events) {
                    if (await_event(p.event,15000)!=0) ++errors;
                } else {
                    unsigned char byte=0;
                    auto got=i%2 ? recv(p.fd[1],&byte,1,0) : read(p.fd[1],&byte,1);
                    if (got!=1 || byte!=static_cast<unsigned char>(i+k)) { ++errors; break; }
                    byte^=0x5a;
                    auto sent=i%2 ? send(p.fd[1],&byte,1,0) : write(p.fd[1],&byte,1);
                    if (sent!=1) { ++errors; break; }
                }
                ++done;
            }
        }});
    }
    auto t=Clock::now();
    core.reconcile_async(plugins);
#ifdef RUTIS_FTLC_AUTO
    until(core,[&]{return (events ? rutis_io_waits() : rutis_io_pending())==n;});
#else
    until(core,[&]{return entered.load()>=std::min(n,unsigned(RUTIS_FIBER_WORKERS+RUTIS_SPARES));});
#endif
    report["startup_ms"]=elapsed(t);
    report["entered"]=entered.load();
    bool timeout=false;
    auto ping=[&] {
        try { must(core.call("fast","ping")==42,"bad service reply"); }
        catch (const std::runtime_error& e) {
            if (std::string(e.what())!="native call timed out") throw;
            timeout=true;
        }
    };
    t=Clock::now();
    ping();
    report["first_ms"]=elapsed(t);
    auto before=cpu_ms();
    t=Clock::now();
    std::this_thread::sleep_for(350ms);
    report["load_cores"]=(cpu_ms()-before)/elapsed(t);
    std::vector<double> calls;
    calls.reserve(60000);
    t=Clock::now();
    before=cpu_ms();
    while (!timeout && elapsed(t)<400) {
        auto one=Clock::now();
        ping();
        if (!timeout) calls.push_back(elapsed(one)*1000);
    }
    double wall=elapsed(t);
    report["per_s"]=calls.empty()?0.:calls.size()*1000./wall;
    report["busy_cores"]=calls.empty()?0.:(cpu_ms()-before)/wall;
    report["timeout"]=timeout;
    if (!calls.empty()) {
        std::sort(calls.begin(),calls.end());
        report["p50_us"]=calls[(calls.size()-1)/2];
        report["p99_us"]=calls[(calls.size()*99+99)/100-1];
        report["max_us"]=calls.back();
    }
    Counters mem{};
    unsigned count=0;
    must(memory_of(process(),&mem,sizeof(mem)) && handles(process(),&count),"process metrics");
    report["ws_mib"]=mem.ws/1048576.;
    report["private_mib"]=mem.private_bytes/1048576.;
    report["handles"]=count;
    // Count all process threads including Windows wait and callback threads.
    void* snapshot=nullptr;
    unsigned threads[2]{};
    must(!capture(process(),0x80,0,&snapshot),"capture thread count");
    auto error=query(snapshot,5,threads,sizeof(threads));
    drop(process(),snapshot);
    must(!error && threads[0],"query thread count");
    report["threads"]=threads[0];
    report["spares"]=rutis_compensations();
    t=Clock::now();
    before=cpu_ms();
    for (unsigned k=0;k<cycles;++k) {
        for (unsigned i=0;i<n;++i) {
            auto& p=peers[i];
            unsigned char value=static_cast<unsigned char>(i+k);
            if (events) must(signal_event(p.event),"event release");
            else must(write(p.fd[0],&value,1)==1,"socket release");
        }
        until(core,[&]{return errors.load() || done.load()==(k+1)*n;});
        must(!errors.load(),"failed callback or payload");
        if (!events) {
            for (unsigned i=0;i<n;++i) {
                unsigned char value=0;
                must(read(peers[i].fd[0],&value,1)==1 &&
                    value==(static_cast<unsigned char>(i+k)^0x5a),"bad echo");
            }
        }
    }
    report["drain_ms"]=elapsed(t);
    report["drain_cpu_ms"]=cpu_ms()-before;
    must(core.call("fast","ping")==42,"post I/O recovery");
    core.shutdown();
    must(core.take_errors().empty(),"unexpected callback failure");
    for (auto& p:peers) p.close_all();
    report["done"]=done.load();
    report["migrations"]=rutis_migrations();
    must(handles(process(),&count),"handles after");
    report["final_handles"]=count;
#ifdef RUTIS_FTLC_AUTO
    report["waits"]=rutis_io_waits();
    report["submitted"]=rutis_io_submitted();
    report["pending"]=rutis_io_pending();
    report["cancelled"]=rutis_io_cancelled();
#endif
    std::printf("%s\n",report.dump().c_str());
}
int main(int argc,char** argv) {
    if (argc!=4) return 2;
    try { run(unsigned(std::atoi(argv[2])),std::string(argv[1])=="event",unsigned(std::atoi(argv[3]))); }
    catch (const std::exception& e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
}
