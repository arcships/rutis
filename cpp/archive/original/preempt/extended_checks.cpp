#include <rutis/core.hpp>
#include <cstdio>
#include <cstring>
#include <thread>
#include <mutex>
#include <pthread.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"
extern "C" uint64_t rutis_io_pending();
extern "C" uint64_t rutis_extended_count(int);
extern "C" unsigned long long rutis_compensations();
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(InitializeCriticalSection) void init_cs(void*);
WIN(EnterCriticalSection) void enter_cs(void*);
WIN(TryEnterCriticalSection) int try_cs(void*);
WIN(LeaveCriticalSection) void leave_cs(void*);
WIN(DeleteCriticalSection) void delete_cs(void*);
WIN(CreateMutexW) void* new_mutex(void*,int,void*);
WIN(WaitForSingleObject) unsigned wait_for(void*,unsigned);
WIN(ReleaseMutex) int give(void*);
WIN(CloseHandle) int close_handle(void*);
WIN(GetProcessHandleCount) int handles(void*,unsigned*);
WIN(GetCurrentThreadId) unsigned tid();
#undef WIN
#define DB(api) extern "C" __attribute__((import_module("winsqlite3.dll"),import_name(#api)))
DB(sqlite3_open) int db_open(const char*,void**);
DB(sqlite3_prepare_v2) int db_prepare(void*,const char*,int,void**,void*);
DB(sqlite3_step) int db_step(void*);
DB(sqlite3_column_int) int db_int(void*,int);
DB(sqlite3_finalize) int db_finalize(void*);
DB(sqlite3_close) int db_close(void*);
#undef DB
static void check(bool ok,const char* why) {if (!ok) throw std::runtime_error(why);}
static unsigned handle_count() {
    unsigned n=0;
    check(handles(process(),&n),"handles");
    return n;
}
static int listener(sockaddr_in& addr) {
    int s=socket(AF_INET,SOCK_STREAM,0);
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(0x7f000001);
    socklen_t len=sizeof(addr);
    check(s>=0 && !bind(s,reinterpret_cast<sockaddr*>(&addr),len) &&
          !getsockname(s,reinterpret_cast<sockaddr*>(&addr),&len),"bind");
    return s;
}
static void files(const char* path) {
    int p[2];
    check(!pipe(p),"pipe");
    int r=dup(p[0]);
    check(r>=0 && !close(p[0]),"pipe alias");
    char data[8]{};
    check(write(p[1],"abc",3)==3 && !close(p[1]) && read(r,data,8)==3 &&
          !std::memcmp(data,"abc",3) && read(r,data,1)==0 && !close(r),"pipe EOF");
    int fd=open(path,O_RDWR|O_CREAT|O_TRUNC,0600);
    int copy=dup(fd);
    check(copy>=0 && write(fd,"abc",3)==3 && lseek(copy,0,SEEK_CUR)==3 &&
          write(copy,"d",1)==1 && lseek(fd,-3,SEEK_CUR)==1 && read(copy,data,6)==3 &&
          !std::memcmp(data,"bcd",3) && read(fd,data,1)==0,"shared offset");
    check(!close(copy) && !close(fd),"close aliases");
    fd=open(path,O_WRONLY|O_APPEND);
    check(fd>=0 && write(fd,"ef",2)==2 && lseek(fd,0,SEEK_CUR)==6 && !close(fd),"append");
    unsigned before=handle_count();
    for (int i=0;i<32;++i) {
        fd=open(path,O_RDONLY);
        check(fd>=0 && read(fd,data,8)==6 && !std::memcmp(data,"abcdef",6) && !close(fd),"reopen");
    }
    check(handle_count()<=before+8,"leaked async handles");
    sockaddr_in addr{};
    int bound=listener(addr);
    int client=socket(AF_INET,SOCK_STREAM,0);
    check(client>=0 && connect(client,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))<0,"connection refusal");
    close(client);
    close(bound);
    auto worker=tid();
    unsigned other=0;
    blocking([&]{other=tid();});
    check(other && other!=worker,"foreign call on worker");
    bool caught=false;
    try { blocking([]{throw std::runtime_error("foreign error");}); }
    catch (const std::exception& e) { caught=std::string(e.what())=="foreign error"; }
    check(caught,"foreign exception lost");
    void* db=nullptr;
    void* st=nullptr;
    check(!db_open(":memory:",&db) && !db_prepare(db,"SELECT 42",-1,&st,nullptr) &&
          db_step(st)==100 && db_int(st,0)==42 && db_step(st)==101 &&
          !db_finalize(st) && !db_close(db),"SQLite statement");
    check(rutis_extended_count(10)==4,"sqlite3_step bypassed dispatch");
}
static void shared_listener(Core& core) {
    sockaddr_in addr{};
    int fd=listener(addr);
    check(!listen(fd,16),"shared listen");
    std::vector<Plugin> tasks;
    std::atomic_uint entered{0},finished{0};
    for (int i=0;i<8;++i) {
        tasks.push_back({"accept"+std::to_string(i),"1",{},[&](Context,const Json&){
            ++entered;
            int peer=accept(fd,nullptr,nullptr);
            check(peer>=0,"shared accept");
            close(peer);
            ++finished;
        }});
    }
    core.reconcile_async(tasks);
    until(core,[&]{return entered.load()==8 && rutis_io_pending()==1;});
    for (int i=0;i<8;++i) {
        int c=socket(AF_INET,SOCK_STREAM,0);
        check(c>=0 && !connect(c,reinterpret_cast<sockaddr*>(&addr),sizeof(addr)),"shared connect");
        close(c);
    }
    until(core,[&]{return finished.load()==8;});
    core.shutdown();
    close(fd);
}
static void saturation(Core& core) {
    std::atomic_uint live{0},returned{0};
    std::atomic_bool release{false},executed{false},cancelled{false};
    std::vector<Plugin> plugins;
    for (int i=0;i<2;++i) {
        plugins.push_back({"occupy"+std::to_string(i),"1",{},[&](Context,const Json&){
            blocking([&]{
                ++live;
                while (!release.load()) std::this_thread::sleep_for(1ms);
            });
            ++returned;
        }});
    }
    core.reconcile_async(plugins);
    until(core,[&]{return live.load()==2;});
    auto queued=rutis_extended_count(12);
    plugins.push_back({"withdraw","1",{},[&](Context,const Json&){
        try {blocking([&]{executed=true;});}
        catch (const std::exception& e) {cancelled=std::string(e.what())=="plugin cancelled";}
    }});
    int p[2];
    check(!pipe(p),"saturation pipe");
    std::atomic_bool read_ok{false};
    plugins.push_back({"independent","1",{},[&](Context,const Json&){
        char c=0;
        read_ok=read(p[0],&c,1)==1 && c=='z';
    }});
    core.reconcile_async(plugins);
    until(core,[&]{return rutis_extended_count(12)>queued && rutis_io_pending()==1;});
    auto disposed=core.dispose("withdraw");
    check(write(p[1],"z",1)==1,"saturation write");
    until(core,[&]{return disposed->done.load() && read_ok.load();});
    check(cancelled && !executed,"queued cancellation");
    release=true;
    until(core,[&]{return returned.load()==2;});
    core.shutdown();
    close(p[0]);close(p[1]);
    check(!executed && !rutis_io_pending(),"foreign queue leak");
}
static void run(const char* path) {
    Core core;
    std::atomic_bool success{false};
    core.reconcile_async({{"files","1",{},[&](Context,const Json&){files(path);success=true;}}});
    until(core,[&]{return success || !core.take_errors().empty();});
    check(success,"file or foreign check failed");
    core.shutdown();
    for (int i=0;i<12;++i) {
        int p[2]{-1,-1};
        sockaddr_in addr{};
        if (i%3==2) {p[0]=listener(addr);check(!listen(p[0],1),"listen");}
        else check(!pipe(p),"cancel pipe");
        std::vector<char> buffer(262144,'a');
        std::atomic_bool failed{false};
        core.reconcile_async({{"cancel","1",{},[&](Context,const Json&){
            if (i%3==0) failed=read(p[0],buffer.data(),1)<0;
            else if (i%3==1) failed=write(p[1],buffer.data(),buffer.size())<0;
            else failed=accept(p[0],nullptr,nullptr)<0;
        }}});
        until(core,[&]{return rutis_io_pending()==1;});
        auto completion=core.dispose("cancel");
        until(core,[&]{return completion->done.load();});
        check(failed && !rutis_io_pending(),"cancel did not drain");
        close(p[0]);
        if (p[1]>=0) close(p[1]);
    }
    core.shutdown();
    shared_listener(core);
    saturation(core);
    std::recursive_mutex recursive;
    pthread_mutex_t pm;
    pthread_mutexattr_t attr;
    check(!pthread_mutexattr_init(&attr) && !pthread_mutexattr_settype(&attr,PTHREAD_MUTEX_RECURSIVE) &&
          !pthread_mutex_init(&pm,&attr),"pthread init");
    uint64_t cs[8]{};
    init_cs(cs);
    void* mutex=new_mutex(nullptr,0,nullptr);
    check(mutex,"mutex");
    std::atomic_uint stage{0};
    Plugin holder{"holder","1",{},[&](Context,const Json&){
        recursive.lock();recursive.lock();
        check(!pthread_mutex_lock(&pm) && !pthread_mutex_lock(&pm),"pthread recursion");
        enter_cs(cs);enter_cs(cs);
        check(!wait_for(mutex,~0u) && !wait_for(mutex,0),"mutex recursion");
        stage=1;
        while (stage.load()==1) std::this_thread::sleep_for(1ms);
        check(give(mutex) && give(mutex),"release");
        leave_cs(cs);leave_cs(cs);
        check(!pthread_mutex_unlock(&pm) && !pthread_mutex_unlock(&pm),"pthread release");
        recursive.unlock();recursive.unlock();
        stage=3;
    }};
    core.reconcile_async({holder});
    until(core,[&]{return stage.load()==1;});
    Plugin waiter{"waiter","1",{},[&](Context,const Json&){
        check(!recursive.try_lock() && pthread_mutex_trylock(&pm)!=0 && !try_cs(cs) &&
              wait_for(mutex,0)==258 && wait_for(mutex,5)==258,"false recursive ownership");
        stage=2;
        recursive.lock();recursive.unlock();
        check(!pthread_mutex_lock(&pm) && !pthread_mutex_unlock(&pm),"pthread waiter");
        enter_cs(cs);leave_cs(cs);
        check(!wait_for(mutex,1000) && give(mutex) && stage.load()==3,"mutex waiter");
        stage=4;
    }};
    core.reconcile_async({holder,waiter});
    until(core,[&]{return stage.load()==4;});
    core.shutdown();
    close_handle(mutex);
    delete_cs(cs);
    pthread_mutex_destroy(&pm);
    pthread_mutexattr_destroy(&attr);
    check(!rutis_compensations() && core.take_errors().empty() && rutis_extended_count(10)==7 &&
          !rutis_extended_count(13),"scheduler cleanup");
    std::puts("PASS pipe EOF, shared cursor, append, handle reuse, refusal, foreign errors, 12 cancellations, shared accept, saturated queue, recursive ownership");
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try {run(argv[1]);}
    catch (const std::exception& e) {
        std::fprintf(stderr,"%s, pending=%lu\n",e.what(),rutis_io_pending());
        return 1;
    }
}
