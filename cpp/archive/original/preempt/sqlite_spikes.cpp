#include <rutis/core.hpp>
#include <cstdio>
#include <thread>
using namespace rutis;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
#include "metrics.hpp"
#define SQL(api) extern "C" __attribute__((import_module("libsqlite3-0.dll"),import_name(#api)))
SQL(sqlite3_open) int db_open(const char*,void**);
SQL(sqlite3_close) int db_close(void*);
SQL(sqlite3_exec) int db_exec(void*,const char*,void*,void*,void*);
SQL(sqlite3_busy_timeout) int db_busy(void*,int);
SQL(sqlite3_prepare_v2) int db_prepare(void*,const char*,int,void**,void*);
SQL(sqlite3_step) int db_step(void*);
SQL(sqlite3_reset) int db_reset(void*);
SQL(sqlite3_finalize) int db_finalize(void*);
SQL(sqlite3_libversion) const char* db_version();
#undef SQL
extern "C" uint64_t rutis_import_stat(unsigned);
extern "C" unsigned long long rutis_compensations();

static void check(bool value,const char* message) {
    if (!value) throw std::runtime_error(message);
}
static void run(const char* path) {
    void *reader=nullptr,*writer=nullptr,*st=nullptr;
    check(!db_open(path,&writer) && !db_exec(writer,
          "PRAGMA journal_mode=DELETE;CREATE TABLE t(x);INSERT INTO t VALUES(42)",nullptr,nullptr,nullptr)
          && !db_open(path,&reader) && !db_busy(reader,80) &&
          !db_prepare(reader,"SELECT x FROM t",-1,&st,nullptr),"database setup");
    std::atomic_uint want{0},locked{0},starting{0},returned{0},released{0};
    std::atomic_bool finished{false},failure{false};
    unsigned inline_hit[4]{},isolated[4]{},busy=0,rows=0,step_direct=0,reset_direct=0;
    double duration[4]{};
    Json report=Json::object();
    report["sqlite"]=db_version();
    Core core;
    std::vector<Plugin> plugins{{"fast","1",{},[](Context ctx,const Json&){
        ctx.provide("fast",{{{"ping","sync"}},[](auto&,auto&)->Json{return 42;}});
    }}};
    core.reconcile_async(plugins);
    until(core,[&]{return core.providers().contains("fast");});
    for (int i=0;i<50;++i) check(core.call("fast","ping")==42,"warmup");
    plugins.push_back({"reader","1",{},[&](Context,const Json&){
        unsigned next=4000,k=0;
        for (unsigned i=1;i<=20000;++i) {
            bool contend=i==next && k<4;
            if (contend) {
                want=k+1;
                while (locked.load()!=k+1) std::this_thread::sleep_for(1ms);
            }
            auto a=rutis_import_stat(0),b=rutis_import_stat(1);
            auto t=Clock::now();
            if (contend) starting=k+1;
            int rc=db_step(st); // One unchanged statement, including on lock contention.
            auto after_step=rutis_import_stat(0);
            step_direct+=unsigned(after_step-a);
            if (contend) {
                duration[k]=elapsed(t);
                inline_hit[k]=unsigned(after_step-a);
                isolated[k]=unsigned(rutis_import_stat(1)-b);
                returned=k+1;
                while (released.load()!=k+1) std::this_thread::sleep_for(1ms);
                ++k;
                next+=4000;
            }
            int reset=db_reset(st);
            reset_direct+=unsigned(rutis_import_stat(0)-after_step);
            if (rc!=(contend?5:100) || reset!=(contend?5:0)) {failure=true;break;}
            if (contend) ++busy;
            else ++rows;
        }
        finished=true;
    }});
    auto start=Clock::now();
    double cpu=cpu_ms();
    core.reconcile_async(plugins);
    for (unsigned k=1;k<=4;++k) {
        until(core,[&]{return want.load()==k || failure.load();});
        check(!failure && !db_exec(writer,"BEGIN EXCLUSIVE",nullptr,nullptr,nullptr),"lock database");
        locked=k;
        until(core,[&]{return starting.load()==k;});
        unsigned progress=0;
        double first=0;
        do {
            auto t=Clock::now();
            check(core.call("fast","ping")==42,"peer");
            if (!first) first=elapsed(t)*1000;
            if (returned.load()==k) break;
            ++progress;
        } while (true);
        check(!db_exec(writer,"COMMIT",nullptr,nullptr,nullptr),"release database");
        released=k;
        auto tag=std::to_string(k);
        report["first_us_"+tag]=first;
        report["duration_ms_"+tag]=duration[k-1];
        report["during_"+tag]=progress;
        report["inline_"+tag]=inline_hit[k-1];
        report["isolated_"+tag]=isolated[k-1];
    }
    until(core,[&]{return finished.load();});
    report["wall_ms"]=elapsed(start);
    report["cores"]=(cpu_ms()-cpu)/elapsed(start);
    Counters mem{};
    check(memory_of(process(),&mem,sizeof(mem)),"memory");
    report["ws_mib"]=mem.ws/1048576.;
    report["private_mib"]=mem.private_bytes/1048576.;
    report["rows"]=rows;
    report["busy"]=busy;
    report["direct"]=rutis_import_stat(0);
    report["step_direct"]=step_direct;
    report["reset_direct"]=reset_direct;
    report["offloaded"]=rutis_import_stat(1);
    report["quarantined"]=rutis_import_stat(3);
    report["live"]=rutis_import_stat(4);
    report["spares"]=rutis_compensations();
    core.shutdown();
    check(!failure && rows==19996 && busy==4 && core.take_errors().empty() &&
          !rutis_import_stat(8) && !rutis_compensations(),"wrong completion");
    check(!db_finalize(st) && !db_close(reader) && !db_close(writer),"database cleanup");
    std::puts(report.dump().c_str());
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try {run(argv[1]);}
    catch (const std::exception& e) {std::fprintf(stderr,"%s\n",e.what());return 1;}
}
