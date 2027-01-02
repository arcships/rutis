#pragma once
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace rutis::embedded {
// Optional benchmark probe. Native GC callbacks must not perform file I/O,
// take a lock or allocate. Drain measurements between jobs on the same lane.
struct Pause {
    using Clock=std::chrono::steady_clock;
    struct Sample {const char* phase; long long ns;};
    static inline thread_local Sample pending[1024];
    static inline thread_local unsigned count=0,lost=0;
    static inline thread_local Clock::time_point start;
    static FILE* log() {
        static FILE* file=[] {
            auto* path=std::getenv("RUTIS_GC_LOG");
            return path && *path ? std::fopen(path,"a") : nullptr;
        }();
        return file;
    }
    static void flush() {
        if (!count && !lost) return;
        auto* file=log();
        if (!file) return;
        static auto* mutex=new std::mutex;
        std::lock_guard guard(*mutex);
        auto tid=std::hash<std::thread::id>{}(std::this_thread::get_id());
        for (unsigned i=0;i<count;++i)
            std::fprintf(file,"%s,%lld,%zu\n",pending[i].phase,pending[i].ns,tid);
        if (lost) std::fprintf(file,"lost,%u,%zu\n",lost,tid);
        count=lost=0;
        std::fflush(file);
    }
    static void finish(const char* phase,Clock::time_point begin) noexcept {
        auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin);
        if (count<1024) pending[count++]={phase,elapsed.count()};
        else ++lost;
    }
    // Counters are prefixed with @ and never interpreted as durations.
    static void metric(const char* name,long long value) noexcept {
        if (!log()) return;
        if (count<1024) pending[count++]={name,value};
        else ++lost;
    }
    static void native(const char* name,bool begin) noexcept {
        if (begin) start=Clock::now();
        else if (start!=Clock::time_point{}) {
            finish(name,start);
            start={};
        }
    }
    const char* phase;
    Clock::time_point begin;
    explicit Pause(const char* name):phase(name) {if(log()) begin=Clock::now();}
    ~Pause() {if(log()) finish(phase,begin);}
};
}
