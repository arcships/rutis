// FTLC's unity translation unit is private to this file.
#include "compiler.hpp"
#include "unity.cpp"
#include <sys/mman.h>
#include <unistd.h>
#include <stdexcept>
#include <condition_variable>
#include <atomic>
#include <thread>

namespace rutis::resident {
namespace {
#define SYS(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
SYS(FlushInstructionCache) int flush(void*,const void*,unsigned long);
SYS(GetCurrentProcess) void* process_handle();
SYS(VirtualQuery) unsigned long query_region(const void*,void*,unsigned long);
struct Region {
    void* base; void* allocation; unsigned alloc, align;
    unsigned long size;
    unsigned state, protect, type, pad;
};
static bool rx(void* p) {
    Region region{};
    return query_region(p,&region,sizeof region)==sizeof region && region.protect==0x20
        && region.state==0x1000 && region.type==0x20000; // RX, committed, private
}
extern "C" __attribute__((import_module("*"),import_name("rutis_entry")))
long long invoke(void*,int,int,int,int);
struct KernelCode final : Transform {
    void* entry=nullptr;
    size_t bytes=0, literals=0;
    KernelCode()=default;
    KernelCode(const KernelCode&)=delete;
    ~KernelCode() override {
        if (entry && munmap(entry,bytes)!=0) std::abort();
    }
    int eval(int x,int state) const override {
        return int(invoke(entry,x,state,0,0));
    }
    std::string suffix() const override {
        // Never hand a pointer into an image to a service. Copy only strings
        // inside the literal section before the old image can be retired.
        auto offset = uintptr_t(invoke(entry,0,0,0,0)) - uintptr_t(entry);
        if (offset<literals || offset>=bytes) throw std::runtime_error("expected literal suffix");
        auto start = static_cast<const char*>(entry)+offset;
        auto end = static_cast<const char*>(std::memchr(start,0,bytes-offset));
        if (!end) throw std::runtime_error("unterminated suffix");
        return std::string(start,end);
    }
    void finalize() {
        using namespace Ftl::Backend;
        bytes = rutis_text.size();
        literals = rutis_literals;
        if (!bytes || !rutis_links) throw std::runtime_error("empty-function");
        void* code=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if (code==MAP_FAILED) throw std::runtime_error("allocation-failed");
        entry=code;
        std::memcpy(entry,rutis_text.data(),bytes);
        if(mprotect(entry,bytes,PROT_READ|PROT_EXEC) || !flush(process_handle(),entry,bytes))
            throw std::runtime_error("jit-not-permitted");
        if (!rx(entry)) throw std::runtime_error("expected-private-rx");
    }
};
void reset(){
    using namespace Ftl;
    release_ast();
    IR::body_free_lists={};
    Types::open_arrays().clear();
    Types::vector_made().clear();
    Types::void_type = nullptr;
    diag_ctx={}; recover_jmp=nullptr; soft_jmp=nullptr; soft_depth=0;
    diag_state()=DiagState{};
    for(int i=0;i<warn_count;++i) diag_state().enabled[i]=warn_groups[i]&WDefault;
    parse_setup=ParseSetup{};
    lex_options=LexOptions{};
    set_line_map(nullptr);
    Backend::rutis_source={};
    Backend::rutis_text.clear();
    Backend::rutis_links=Backend::rutis_literals=0;
    arena().clear_session();
}
void build(const std::string& src, bool diagnostic, KernelCode& target) {
    using namespace Ftl;
    struct Pass {
        Pass() {reset();}
        ~Pass() {reset();}
    } pass;
    Backend::rutis_source=src;
    char driver[]="rutis",opt[]="-O2";
#ifdef RUTIS_CPP_ENGINE
    opt[2]='0';
#endif
#ifdef RUTIS_CPP_ENGINE
    char service[]="plugin.cpp", message[]="unavailable.cpp";
#else
    char service[]="transform.cpp", message[]="unavailable.cpp";
#endif
    char* args[]={driver,opt,diagnostic ? message : service,nullptr};
    set_jobs(1);
    Options o=parse_args(3,args);
    o.reactor=true;
    if(compile(o,nullptr,nullptr)) throw std::runtime_error("compile-error");
    target.finalize();
}

#undef SYS
} // namespace

// FTLC has process-wide mutable state. One worker owns all its sessions.
// The owner publishes transforms. Calls pin their executable image.
struct Compiler::Worker {
    inline static std::atomic<bool> claimed{false};
    std::thread thread;
    std::mutex mu;
    std::condition_variable wake;
    std::string input, error;
    std::unique_ptr<Transform> result;
    bool pending=false, closing=false, diagnostic=false;

    Worker() {
        if (claimed.exchange(true)) throw std::logic_error("one compiler per process");
        try {
            thread=std::thread([this] {
                Ftl::run_with_large_stack(128UL<<20, serve, this);
            });
        } catch (...) { claimed=false; throw; }
    }
    ~Worker() {
        { std::lock_guard<std::mutex> lock(mu); closing=true; }
        wake.notify_all();
        thread.join();
        claimed=false;
    }
    static int serve(void* data) {
        auto& w=*static_cast<Worker*>(data);
        std::unique_lock<std::mutex> lock(w.mu);
        for (;;) {
            w.wake.wait(lock,[&]{return w.closing || w.pending;});
            if (w.closing) return 0;
            try {
                auto code=std::make_unique<KernelCode>();
                build(w.input,w.diagnostic,*code);
                w.result=std::move(code);
            } catch (const std::exception& e) { w.error=e.what(); }
            w.pending=false;
            w.wake.notify_one();
        }
    }
};

Compiler::Compiler() = default;
Compiler::~Compiler() = default;
std::unique_ptr<Transform> Compiler::compile(const std::string& source, bool diagnostic) {
    auto unit=source+(diagnostic ? R"cpp(
extern "C" __attribute__((export_name("rutis_entry")))
long long rutis_apply(int,int,int,int) {
    static_assert(__is_same(decltype(unavailable),const char*()), "expected const char* unavailable()");
    return reinterpret_cast<long long>(unavailable());
}
)cpp" : R"cpp(
extern "C" __attribute__((export_name("rutis_entry")))
long long rutis_apply(int x,int state,int,int) {
    static_assert(__is_same(decltype(transform),int(int,int)), "expected int transform(int,int)");
    return transform(x,state);
}
)cpp");
    return module(unit,diagnostic);
}
std::unique_ptr<Transform> Compiler::module(const std::string& source,bool diagnostic) {
    if (!worker) worker=std::make_unique<Worker>();
    auto& w=*worker;
    std::unique_lock<std::mutex> lock(w.mu);
    w.diagnostic=diagnostic;
    w.input=source;
    w.error.clear();
    w.pending=true;
    w.wake.notify_one();
    w.wake.wait(lock,[&]{return !w.pending;});
    if (!w.result) throw std::runtime_error(w.error);
    return std::move(w.result);
}
} // namespace rutis::resident
