#include <rutis/core.hpp>
#include <cstdio>
#include <thread>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"
extern "C" uint64_t rutis_io_pending();
extern "C" uint64_t rutis_io_submitted();
extern "C" uint64_t rutis_io_cancelled();
extern "C" uint64_t rutis_io_waits();
extern "C" unsigned long long rutis_compensations();
#define WIN(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN(CreateEventW) void* new_event(void*,int,int,void*);
WIN(WaitForSingleObject) unsigned wait_event(void*,unsigned);
WIN(CloseHandle) int close_handle(void*);
#undef WIN
static void check(bool condition,const char* text) {
    if (!condition) throw std::runtime_error(text);
}
static void run(const char* path) {
    int fd=open(path,O_CREAT|O_TRUNC|O_RDWR,0600);
    check(fd>=0 && lseek(fd,7,SEEK_SET)==7,"create temporary file");
    int pair[2];
    check(!socketpair(AF_UNIX,SOCK_STREAM,0,pair),"socketpair");
    auto event=new_event(nullptr,1,0,nullptr);
    check(event,"create event");
    Core core;
    std::atomic_uint stage{0};
    Plugin test{"io","1",{},[&](Context,const Json&){
        unsigned char byte=0;
        if (wait_event(event,10)!=258) return;
        ++stage;
        auto count=rutis_io_submitted();
        if (pwrite(fd,"ok",2,19)!=2 || lseek(fd,0,SEEK_CUR)!=7) return;
        ++stage;
        char data[2]={};
        if (pread(fd,data,2,19)!=2 || data[0]!='o' || data[1]!='k' ||
            pread(fd,data,1,21)!=0 || lseek(fd,0,SEEK_CUR)!=7 ||
            rutis_io_submitted()!=count+3) return;
        ++stage;
        if (recv(pair[1],&byte,1,MSG_DONTWAIT)!=-1 || rutis_io_submitted()!=count+3) return;
        ++stage;
        timeval tv{0,30000};
        if (setsockopt(pair[1],SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv))) return;
        auto start=Clock::now();
        if (read(pair[1],&byte,1)!=-1 || errno!=EAGAIN || Clock::now()-start<25ms) return;
        ++stage;
        tv.tv_usec=0;
        if (setsockopt(pair[1],SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv))) return;
        if (read(pair[1],&byte,1)!=0) return;
        ++stage;
    }};
    core.reconcile_async({test});
    until(core,[&]{return stage.load()==5 && rutis_io_pending()==1;});
    close(pair[0]);
    until(core,[&]{return stage.load()==6;});
    core.shutdown();
    close(pair[1]);
    close(fd);
    for (unsigned k=0;k<12;++k) {
        check(!socketpair(AF_UNIX,SOCK_STREAM,0,pair),"cancel socketpair");
        std::atomic_bool finished{false};
        auto waits=rutis_io_waits();
        core.reconcile_async({{"cancel","1",{},[&](Context,const Json&){
            char c=0;
            if (k%2) finished=wait_event(event,~0u)==~0u;
            else finished=recv(pair[1],&c,1,0)==-1;
        }}});
        until(core,[&]{return k%2 ? rutis_io_waits()>waits : rutis_io_pending()==1;});
        auto completion=core.dispose("cancel");
        until(core,[&]{return completion->done.load();});
        check(finished && !rutis_io_pending(),"cancellation did not drain");
        close(pair[0]);
        close(pair[1]);
    }
    close_handle(event);
    core.shutdown();
    check(!rutis_compensations() && rutis_io_cancelled()>=7 && core.take_errors().empty(),"cleanup");
    std::puts("PASS pread/pwrite offsets and EOF, nonblocking recv, event and socket timeouts, peer EOF, 12 cancellations");
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try {run(argv[1]);}
    catch (const std::exception& e) {
        std::fprintf(stderr,"%s, submitted=%lu pending=%lu cancelled=%lu waits=%lu\n",
                     e.what(),rutis_io_submitted(),rutis_io_pending(),rutis_io_cancelled(),rutis_io_waits());
        return 1;
    }
}
