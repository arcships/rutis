#include <rutis/core.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <cerrno>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"
extern "C" unsigned long long rutis_compensations();
extern "C" uint64_t rutis_io_pending();
#ifdef RUTIS_FTLC_EXTENDED
extern "C" uint64_t rutis_extended_count(int);
#endif
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(CreatePipe) int create_pipe(void**,void**,void*,unsigned);
WIN(ReadFile) int read_file(void*,void*,unsigned,unsigned*,void*);
WIN(WriteFile) int write_file(void*,const void*,unsigned,unsigned*,void*);
WIN(CreateMutexW) void* create_mutex(void*,int,void*);
WIN(WaitForSingleObject) unsigned wait_mutex_handle(void*,unsigned);
WIN(ReleaseMutex) int release_mutex(void*);
WIN(CloseHandle) int close_handle(void*);
WIN(AcquireSRWLockExclusive) void take_ex(void*);
WIN(ReleaseSRWLockExclusive) void give_ex(void*);
WIN(AcquireSRWLockShared) void take_sh(void*);
WIN(ReleaseSRWLockShared) void give_sh(void*);
WIN(InitializeCriticalSection) void init_cs(void*);
WIN(EnterCriticalSection) void enter_cs(void*);
WIN(LeaveCriticalSection) void leave_cs(void*);
WIN(DeleteCriticalSection) void delete_cs(void*);
WIN(GetProcessHandleCount) int handles(void*,unsigned*);
WIN(PssCaptureSnapshot) unsigned capture(void*,unsigned,unsigned,void**);
WIN(PssQuerySnapshot) unsigned query(void*,int,void*,unsigned);
WIN(PssFreeSnapshot) unsigned drop(void*,void*);
#undef WIN
#ifdef RUTIS_FTLC_PROBE
#define DB(api) extern "C" __attribute__((import_module("libsqlite3-0.dll"),import_name(#api)))
#define VENDOR(api) extern "C" __attribute__((import_module("rutis-fixture.dll"),import_name(#api)))
VENDOR(vendor_wait) int wait_inside(void*,unsigned,unsigned*);
VENDOR(vendor_mix) double mixed(double,int,float,uint64_t,int,double,const char*,int,int,int,int,int);
VENDOR(vendor_store) void store_value(int*);
VENDOR(vendor_float) float scaled(float);
VENDOR(vendor_zero) uint64_t constant();
#define SYS_DLL(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
SYS_DLL(CreateEventW) void* make_gate(void*,int,int,void*);
SYS_DLL(SetEvent) int signal_gate(void*);
SYS_DLL(GetCurrentThreadId) unsigned calling_tid();
SYS_DLL(SetLastError) void set_code(unsigned);
SYS_DLL(GetLastError) unsigned get_code();
#ifdef RUTIS_FTLC_ADAPTIVE
extern "C" uint64_t rutis_isolated_calls();
#endif
#else
#define DB(api) extern "C" __attribute__((import_module("winsqlite3.dll"),import_name(#api)))
#endif
DB(sqlite3_open) int db_open(const char*,void**);
DB(sqlite3_prepare_v2) int db_prepare(void*,const char*,int,void**,void*);
DB(sqlite3_step) int db_step(void*);
DB(sqlite3_column_int) int db_int(void*,int);
DB(sqlite3_finalize) int db_finalize(void*);
DB(sqlite3_close) int db_close(void*);
DB(sqlite3_busy_timeout) int db_busy(void*,int);
DB(sqlite3_exec) int db_exec(void*,const char*,void*,void*,void*);
#undef DB

static void check(bool ok,const char* text) {
    if (!ok) throw std::runtime_error(text);
}
static int sql(void* db,const char* statement) {return db_exec(db,statement,nullptr,nullptr,nullptr);}
static unsigned thread_count() {
    void* snapshot=nullptr;
    unsigned info[2]{};
    check(!capture(process(),0x80,0,&snapshot),"thread snapshot");
    auto error=query(snapshot,5,info,sizeof(info));
    drop(process(),snapshot);
    check(!error && info[0],"thread count");
    return info[0];
}
#ifdef RUTIS_FTLC_LEARN_BENCH
#include "rare_bench.inc"
#endif
struct Pair { int fd[2]; };
static void run(const std::string& kind,unsigned n,const char* path) {
#ifdef RUTIS_FTLC_LEARN_BENCH
    if (kind=="rare" || kind=="cold" || kind=="aliases") {rare(kind,n);return;}
#endif
    bool active=kind=="disk" || kind=="stream" || kind=="dns" || kind=="connect";
#ifdef RUTIS_FTLC_PROBE
    active=active || kind=="vendor_fast";
#endif
    const unsigned block=65536;
    std::vector<char> src(block*4,'r'),dst(block*4,0);
    std::vector<Pair> pipes(n);
    std::vector<void*> readers(n),writers(n);
    std::vector<void*> db(n,nullptr);
    void *writer=nullptr,*lock=nullptr;
    uint64_t section[8]{};
#ifdef RUTIS_FTLC_PROBE
    void* gate=kind=="vendor" ? make_gate(nullptr,1,0,nullptr) : nullptr;
    if (kind=="vendor") check(gate,"gate");
    std::atomic_uint different_thread{0};
#endif
    int fd=-1;
    sockaddr_in addr{};
    if (kind=="pipe" || kind=="write") {
        for (auto& p:pipes) check(!pipe(p.fd),"pipe");
    } else if (kind=="rawpipe") {
        for (unsigned i=0;i<n;++i) check(create_pipe(&readers[i],&writers[i],nullptr,65536),"CreatePipe");
    } else if (kind=="sql") {
        check(!db_open(path,&writer) && !sql(writer,"CREATE TABLE t(x);"),"create database");
        for (auto& h:db) check(!db_open(path,&h) && !db_busy(h,10000),"open connection");
        check(!sql(writer,"BEGIN EXCLUSIVE"),"exclusive transaction");
    } else if (kind=="srw") take_ex(&lock);
    else if (kind=="mutex") {lock=create_mutex(nullptr,1,nullptr);check(lock,"create mutex");}
    else if (kind=="cs") {init_cs(section);enter_cs(section);}
    else if (kind=="disk" || kind=="stream") {
        fd=open(path,O_CREAT|O_TRUNC|O_RDWR,0600);
        check(fd>=0,"open");
    } else if (kind=="accept") {
        fd=socket(AF_INET,SOCK_STREAM,0);
        addr.sin_family=AF_INET;
        addr.sin_addr.s_addr=htonl(0x7f000001);
        socklen_t len=sizeof(addr);
        check(fd>=0 && !bind(fd,reinterpret_cast<sockaddr*>(&addr),len) && !listen(fd,8) &&
              !getsockname(fd,reinterpret_cast<sockaddr*>(&addr),&len),"listen");
    }
    std::atomic_uint started{0},done{0},failed{0},iterations{0};
    std::atomic_bool stop{false};
    Core core;
    std::vector<Plugin> plugins{{"fast","1",{},[](Context ctx,const Json&){
        ctx.provide("fast",{{{"ping","sync"}},[](auto&,auto&)->Json{return 42;}});
    }}};
    core.reconcile_async(plugins);
    until(core,[&]{return core.providers().contains("fast");});
    for (unsigned i=0;i<50;++i) check(core.call("fast","ping")==42,"warmup");
    unsigned initial=thread_count();
    for (unsigned i=0;i<n;++i) {
        plugins.push_back({"block"+std::to_string(i),"1",{},[&,i](Context,const Json&){
            ++started;
            bool ok=true;
#ifdef RUTIS_FTLC_PROBE
            if (kind=="vendor") {
                unsigned actual=0;
                unsigned origin=calling_tid();
                int changed=wait_inside(gate,origin,&actual);
                if (changed==1) ++different_thread;
                ok=actual && changed>=0 && origin==calling_tid();
                set_code(761);
                double value=mixed(0.25,-3,1.5f,0xabcdef1122334455ULL,2,2.75,"ok",3,4,5,6,7);
                auto code=get_code();
                int out=0;
                store_value(&out);
                ok=ok && value==140.5 && code==762 && out==9 && scaled(1.5f)==2.25f &&
                    constant()==0xcafed00ddeadbeefULL;
            } else
#endif
            if (kind=="pipe") {
                unsigned char c=0;
                ok=read(pipes[i].fd[0],&c,1)==1 && c==i;
            } else if (kind=="rawpipe") {
                unsigned char c=0;
                unsigned got=0;
                ok=read_file(readers[i],&c,1,&got,nullptr) && got==1 && c==i;
            } else if (kind=="write") {
                ok=write(pipes[i].fd[1],src.data(),src.size())==long(src.size());
            } else if (kind=="srw") {
                if (i%2) {take_sh(&lock);give_sh(&lock);}
                else {take_ex(&lock);give_ex(&lock);}
            } else if (kind=="mutex") {
                ok=!wait_mutex_handle(lock,~0u) && !wait_mutex_handle(lock,0) &&
                   release_mutex(lock) && release_mutex(lock);
            } else if (kind=="cs") {
                enter_cs(section);enter_cs(section);leave_cs(section);leave_cs(section);
            } else if (kind=="sql") {
                ok=!sql(db[i],"INSERT INTO t VALUES(1)");
            } else if (kind=="accept") {
                int c=accept(fd,nullptr,nullptr);
                ok=c>=0;
                if (ok) close(c);
            } else {
                while (!stop.load() && ok) {
#ifdef RUTIS_FTLC_PROBE
                    if (kind=="vendor_fast") ok=constant()==0xcafed00ddeadbeefULL;
                    else
#endif
                    if (kind=="disk") {
                        src[0]=char(iterations.load());
                        ok=lseek(fd,0,SEEK_SET)==0 && write(fd,src.data(),block)==block &&
                           lseek(fd,0,SEEK_SET)==0 && read(fd,dst.data(),block)==block &&
                           !std::memcmp(src.data(),dst.data(),block);
                    } else if (kind=="stream") {
                        // 16 MiB per sweep. Only seek when changing direction.
                        ok=lseek(fd,0,SEEK_SET)==0;
                        for (unsigned j=0;j<64 && ok;++j) {
                            src[0]=char(j+iterations.load());
                            ok=write(fd,src.data(),src.size())==long(src.size());
                        }
                        ok=ok && lseek(fd,0,SEEK_SET)==0;
                        for (unsigned j=0;j<64 && ok;++j) {
                            src[0]=char(j+iterations.load());
                            ok=read(fd,dst.data(),dst.size())==long(dst.size()) && src==dst;
                        }
                    } else if (kind=="dns") {
                        addrinfo hints{},*result=nullptr;
                        hints.ai_socktype=SOCK_STREAM;
                        ok=!getaddrinfo("localhost","80",&hints,&result) && result;
                        if (result) freeaddrinfo(result);
                    } else if (kind=="connect") {
                        int pair[2];
                        ok=socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0;
                        if (ok) {
                            char c=0;
                            ok=write(pair[0],"a",1)==1 && read(pair[1],&c,1)==1 && c=='a';
                            close(pair[0]);close(pair[1]);
                        }
                    } else ok=false;
                    if (ok) ++iterations;
                }
            }
            if (!ok) {std::fprintf(stderr,"case %s error %d\n",kind.c_str(),errno);++failed;}
            ++done;
        }});
    }
    Json report=Json::object();
    auto t=Clock::now();
    core.reconcile_async(plugins);
#if defined(RUTIS_FTLC_EXTENDED) && (!defined(RUTIS_FTLC_PROBE) || defined(RUTIS_FTLC_ADAPTIVE))
    until(core,[&]{return failed.load() || (started.load()==n && (!active || iterations.load()));});
#else
    until(core,[&]{return failed.load() || !n || (started.load() && (!active || iterations.load()));});
#endif
    check(!failed,"startup");
    report["start_ms"]=elapsed(t);
    bool timeout=false;
    auto ping=[&] {
        try {check(core.call("fast","ping")==42,"bad ping");}
        catch (const std::runtime_error& e) {
            if (std::string(e.what())!="native call timed out") throw;
            timeout=true;
        }
    };
    t=Clock::now();ping();
    report["first_ms"]=elapsed(t);
    auto cpu=cpu_ms();t=Clock::now();
    unsigned at=iterations.load();
    std::this_thread::sleep_for(350ms);
    auto duration=elapsed(t);
    report["load_cores"]=(cpu_ms()-cpu)/duration;
    report["iterations_s"]=(iterations.load()-at)*1000./duration;
    report["entered"]=started.load();
    report["pending"]=rutis_io_pending();
    report["threads"]=thread_count();
    report["initial_threads"]=initial;
    std::vector<double> samples;
    samples.reserve(60000);
    at=iterations.load();
    cpu=cpu_ms();t=Clock::now();
    while (!timeout && elapsed(t)<400) {
        auto start=Clock::now();
        ping();
        if (!timeout) samples.push_back(elapsed(start)*1000.);
    }
    duration=elapsed(t);
    report["mixed_iterations_s"]=samples.empty()?0.:(iterations.load()-at)*1000./duration;
    report["busy_cores"]=samples.empty()?0.:(cpu_ms()-cpu)/duration;
    report["per_s"]=samples.empty()?0.:samples.size()*1000./duration;
    report["timeout"]=timeout;
    if (!samples.empty()) {
        std::sort(samples.begin(),samples.end());
        report["p50_us"]=samples[(samples.size()-1)/2];
        report["p99_us"]=samples[(samples.size()*99+99)/100-1];
        report["max_us"]=samples.back();
    }
    Counters mem{};
    unsigned handle_count=0;
    check(memory_of(process(),&mem,sizeof(mem)) && handles(process(),&handle_count),"memory");
    report["peak_ws_mib"]=mem.peak_ws/1048576.;
    report["ws_mib"]=mem.ws/1048576.;
    report["private_mib"]=mem.private_bytes/1048576.;
    report["handles"]=handle_count;
    report["spares"]=rutis_compensations();
    check(!failed.load() && (!n || !done.load()),"premature completion");
    t=Clock::now();
    stop=true;
#ifdef RUTIS_FTLC_PROBE
    if (gate) check(signal_gate(gate),"release vendor");
#endif
    if (kind=="pipe") {
        for (unsigned i=0;i<n;++i) {
            unsigned char c=static_cast<unsigned char>(i);
            check(write(pipes[i].fd[1],&c,1)==1,"release pipe");
        }
    } else if (kind=="rawpipe") {
        for (unsigned i=0;i<n;++i) {
            unsigned put=0;
            unsigned char c=static_cast<unsigned char>(i);
            check(write_file(writers[i],&c,1,&put,nullptr) && put==1,"release native pipe");
        }
    } else if (kind=="write") {
        size_t total=0;
        while (total<src.size()) {
            auto got=read(pipes[0].fd[0],dst.data()+total,dst.size()-total);
            check(got>0,"pipe drain");
            total+=got;
        }
        check(src==dst,"pipe bytes");
    } else if (kind=="srw") give_ex(&lock);
    else if (kind=="mutex") check(release_mutex(lock),"release mutex");
    else if (kind=="cs") leave_cs(section);
    else if (kind=="sql") check(!sql(writer,"COMMIT"),"release database");
    else if (kind=="accept") {
        int c=socket(AF_INET,SOCK_STREAM,0);
        check(c>=0 && !connect(c,reinterpret_cast<sockaddr*>(&addr),sizeof(addr)),"release accept");
        close(c);
    }
    until(core,[&]{return done.load()==n;});
    report["drain_ms"]=elapsed(t);
    check(!failed.load() && !rutis_io_pending() && core.call("fast","ping")==42,"recovery");
    core.shutdown();
    check(core.take_errors().empty(),"plugin failure");
    if (kind=="pipe" || kind=="write") for (auto& p:pipes) {close(p.fd[0]);close(p.fd[1]);}
    if (kind=="sql") {
        void* st=nullptr;
        check(!db_prepare(writer,"SELECT count(*) FROM t",-1,&st,nullptr) &&
              db_step(st)==100 && db_int(st,0)==int(n) && !db_finalize(st),"committed rows");
        for (auto h:db) check(!db_close(h),"close");
        check(!db_close(writer),"close writer");
    }
    if (kind=="rawpipe") for (unsigned i=0;i<n;++i) {close_handle(readers[i]);close_handle(writers[i]);}
    if (kind=="cs") delete_cs(section);
    if (kind=="mutex") close_handle(lock);
    if (fd>=0) close(fd);
    report["done"]=done.load();
#ifdef RUTIS_FTLC_LEARN_BENCH
    import_stats(report);
#endif
#ifdef RUTIS_FTLC_PROBE
    if (gate) close_handle(gate);
    report["different_thread"]=different_thread.load();
#ifdef RUTIS_FTLC_ADAPTIVE
    report["isolated"]=rutis_isolated_calls();
#endif
#endif
#ifdef RUTIS_FTLC_EXTENDED
    const char* names[]={"pipe_reads","pipe_writes","reads","writes","seeks","lookups","connects","accepts","appends","lock_waits","external","deferred","queued","dispatch_errors","disk_pending","disk_waits"};
    for (int i=0;i<16;++i) report[names[i]]=rutis_extended_count(i);
#ifdef RUTIS_FTLC_ADAPTIVE
    report["quick"]=rutis_extended_count(16);
    report["event_reuses"]=rutis_extended_count(17);
    report["prefetches"]=rutis_extended_count(18);
    report["cache_hits"]=rutis_extended_count(19);
#endif
#endif
    std::printf("%s\n",report.dump().c_str());
}
int main(int argc,char** argv) {
    if (argc!=4) return 2;
    try {run(argv[1],unsigned(std::atoi(argv[2])),argv[3]);}
    catch (const std::exception& e) { std::fprintf(stderr,"%s\n",e.what());return 1; }
}
