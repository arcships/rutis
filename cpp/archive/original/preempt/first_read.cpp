#include <rutis/core.hpp>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <thread>
#include <netdb.h>
#include <sys/socket.h>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"
extern "C" unsigned long long rutis_compensations();
#ifdef RUTIS_FTLC_EXTENDED
extern "C" uint64_t rutis_extended_count(int);
#endif
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(CreateFileA) void* create_file(const char*,unsigned,unsigned,void*,unsigned,unsigned,void*);
WIN(WriteFile) int write_file(void*,void*,unsigned,unsigned*,void*);
WIN(CloseHandle) int close_handle(void*);
#undef WIN
static void check(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }
constexpr unsigned block=65536,count=1024;
// Prepare a new 64 MiB fixture outside the measurement. Bypass Windows'
// file cache on the writer only. The plugin reads an ordinary descriptor.
static void prepare(const char* path) {
    std::vector<char> raw(16*block+65536);
    auto data=reinterpret_cast<char*>((reinterpret_cast<uint64_t>(raw.data())+65535)&~uint64_t(65535));
    void* file=create_file(path,0x40000000u,7,nullptr,1,0xa0000080u,nullptr);
    check(file!=reinterpret_cast<void*>(-1LL),"create unbuffered fixture");
    for (unsigned i=0;i<count;i+=16) {
        for (unsigned j=0;j<16;++j) std::memset(data+j*block,(i+j)%251,block);
        unsigned bytes=0;
        check(write_file(file,data,16*block,&bytes,nullptr) && bytes==16*block,"fixture write");
    }
    check(close_handle(file),"close fixture");
}
static void run(const char* path,bool probe) {
    prepare(path);
    Core core;
    std::atomic_bool ready{false},go{false},done{false},failed{false};
    std::vector<char> data(block),expected(block);
    std::vector<Plugin> plugins{{"fast","1",{},[](Context ctx,const Json&){
        ctx.provide("fast",{{{"ping","sync"}},[](auto&,auto&)->Json{return 42;}});
    }},{"reader","1",{},[&](Context,const Json&){
        int fd=open(path,O_RDONLY);
        ready=true;
        while (!go.load()) std::this_thread::sleep_for(1ms);
        for (unsigned i=0;i<count;++i) {
            std::memset(expected.data(),i%251,block);
            if (read(fd,data.data(),block)!=block || data!=expected) {failed=true;break;}
        }
        if (read(fd,data.data(),1)!=0 || close(fd)) failed=true;
        done=true;
    }}};
    core.reconcile_async(plugins);
    until(core,[&]{return ready && core.providers().contains("fast");});
    for (int i=0;i<50;++i) check(core.call("fast","ping")==42,"warmup");
    std::vector<double> latency;
    latency.reserve(20000);
    double cpu=cpu_ms();
    auto start=Clock::now();
    go=true;
    while (!done.load()) {
        auto t=Clock::now();
        check(core.call("fast","ping")==42,"ping");
        latency.push_back(elapsed(t)*1000);
    }
    auto ms=elapsed(start);
    check(!failed && !latency.empty(),"readback mismatch");
    Json result=Json::object();
    result["cores"]=(cpu_ms()-cpu)/ms;
    result["read_ms"]=ms;
    result["calls"]=latency.size();
    std::sort(latency.begin(),latency.end());
    result["p99_us"]=latency[(latency.size()*99+99)/100-1];
    result["max_us"]=latency.back();
    Counters mem{};
    check(memory_of(process(),&mem,sizeof(mem)),"memory");
    result["ws_mib"]=mem.ws/1048576.;
    result["private_mib"]=mem.private_bytes/1048576.;
#ifdef RUTIS_FTLC_EXTENDED
    result["disk_pending"]=rutis_extended_count(14);
    result["disk_waits"]=rutis_extended_count(15);
#ifdef RUTIS_FTLC_ADAPTIVE
    result["prefetches"]=rutis_extended_count(18);
    result["event_reuses"]=rutis_extended_count(17);
#endif
    check(rutis_extended_count(2)==count+1 && !rutis_extended_count(10),"wrong disk adapter");
    if (probe) {
        std::atomic_uint answers{0};
        std::atomic_bool resolved{false};
        plugins.push_back({"dns","1",{},[&](Context,const Json&){
            addrinfo hints{},*list=nullptr;
            hints.ai_socktype=SOCK_STREAM;
            if (!getaddrinfo("example.com","443",&hints,&list)) {
                for (auto* p=list;p;p=p->ai_next) ++answers;
                freeaddrinfo(list);
            }
            resolved=true;
        }});
        core.reconcile_async(plugins);
        until(core,[&]{return resolved.load();});
        result["example_com_answers"]=answers.load();
        result["dns_deferred"]=rutis_extended_count(11);
        check(answers.load()>0 && rutis_extended_count(5)==1,"DNS failed");
    }
#endif
    core.shutdown();
    check(core.take_errors().empty() && !rutis_compensations(),"worker failure");
    result["spares"]=rutis_compensations();
    std::printf("%s\n",result.dump().c_str());
}
int main(int argc,char** argv) {
    if (argc!=2 && argc!=3) return 2;
    try {run(argv[1],argc==3 && std::string(argv[2])=="--dns");}
    catch (const std::exception& e) {std::fprintf(stderr,"%s\n",e.what());return 1;}
}
