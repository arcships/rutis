// Included by portable_module.inc. The compiler is part of the installed
// package. Never resolve it from PATH, the plugin's project or a shell.
#include <cstdint>
#include <memory>
#include <cstring>
#ifndef _WIN32
#include <sys/mman.h>
#include <sys/stat.h>
#endif

namespace rutis::detail {
namespace {
namespace fs=std::filesystem;
constexpr const char* module_flags[]={
    "-std=c++23","-O0","--cache=off","--rutis-incremental","-j1","-Werror=return-local-addr","-Werror=dangling",
    "-Werror=use-after-move","-Werror=resource-copy","-Werror=iterator-invalidation"
};
static fs::path ftlc_path() {
    static const int anchor=1;
#ifdef _WIN32
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor),&module))
        throw std::runtime_error("cannot locate Rutis installation");
    std::wstring name(32768,L'\0');
    auto n=GetModuleFileNameW(module,name.data(),DWORD(name.size()));
    if (!n || n>=name.size()) throw std::runtime_error("cannot locate Rutis installation");
    auto dir=fs::path(name.substr(0,n)).parent_path();
    auto binary=dir/L"rutis-ftlc.exe";
#else
    Dl_info info{};
    if (!dladdr(&anchor,&info) || !info.dli_fname) throw std::runtime_error("cannot locate Rutis installation");
    auto dir=fs::canonical(info.dli_fname).parent_path();
    auto binary=dir/"rutis-ftlc";
    if (!fs::exists(binary) && dir.filename()=="lib") binary=dir.parent_path()/"bin/rutis-ftlc";
#endif
    if (!fs::is_regular_file(binary)) throw std::runtime_error("missing bundled rutis-ftlc");
    return binary;
}

// The compiler emits the same entry and callback ABI for every host of
// a given CPU. Keep the native host ABI on the rest of the C++ API.
#if defined(__x86_64__) && !defined(_WIN32)
#define RUTIS_IMAGE_ABI __attribute__((ms_abi))
#else
#define RUTIS_IMAGE_ABI
#endif
struct NativeImage {
    using Word=Module::Word;
#if defined(__aarch64__) || defined(_M_ARM64)
    using Entry=Word(*)(Word,Word,Word,Word);
#else
    using Entry=Word(RUTIS_IMAGE_ABI *)(int,int,int,int);
#endif
    struct Bridge {
        Module* frame;
        Word(RUTIS_IMAGE_ABI *callback)(Module*,int,const char*,const char*,Word,Word);
        Module::Phase phase;
        const char* target;
        const char* operation;
    };
    static_assert(sizeof(Bridge)==sizeof(Module));
    static Word RUTIS_IMAGE_ABI send(Module* m,int op,const char* a,const char* b,Word x,Word y) {
        return m->dispatch(m->owner,op,a,b,x,y);
    }
    void* memory=nullptr;
    size_t length=0;
    NativeImage()=default;
    NativeImage(const NativeImage&)=delete;
    ~NativeImage() {
        if (!memory) return;
#ifdef _WIN32
        VirtualFree(memory,0,MEM_RELEASE);
#else
        munmap(memory,length);
#endif
    }
    void load(const fs::path& output) {
        std::ifstream in(output,std::ios::binary|std::ios::ate);
        auto n=in.tellg();
#if defined(__aarch64__) || defined(_M_ARM64)
        constexpr char magic[]="RUTIS-A2";
#elif defined(__x86_64__) || defined(_M_X64)
        constexpr char magic[]="RUTIS-X2";
#else
#error "Rutis FTLC requires x86-64 or ARM64"
#endif
        char header[sizeof(magic)-1];
        if (n<=std::streamoff(sizeof(header)) || n>64*1024*1024)
            throw std::runtime_error("invalid FTLC image size");
        if (!in.seekg(0).read(header,sizeof(header)) || std::memcmp(header,magic,sizeof(header)))
            throw std::runtime_error("incompatible FTLC module format");
        length=size_t(n)-sizeof(header);
#ifdef _WIN32
        memory=VirtualAlloc(nullptr,length,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#else
        memory=mmap(nullptr,length,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if (memory==MAP_FAILED) memory=nullptr;
#endif
        if (!memory) throw std::runtime_error("cannot allocate FTLC image");
        auto bytes=static_cast<char*>(memory);
        if (!in.read(bytes,std::streamsize(length))) throw std::runtime_error("truncated FTLC image");
#ifdef _WIN32
        DWORD previous;
        if (!VirtualProtect(memory,length,PAGE_EXECUTE_READ,&previous) ||
            !FlushInstructionCache(GetCurrentProcess(),memory,length))
            throw std::runtime_error("cannot finalize FTLC image");
#else
        if (mprotect(memory,length,PROT_READ|PROT_EXEC)) throw std::runtime_error("executable memory denied");
        __builtin___clear_cache(bytes,bytes+length);
#endif
    }
    void apply(Module& m) const {
        Bridge args{&m,send,m.phase,m.target,m.operation};
        auto ptr=reinterpret_cast<std::uintptr_t>(&args);
        auto fn=reinterpret_cast<Entry>(memory);
        if (fn(int(ptr),int(ptr>>32),0,0)!=1) throw std::runtime_error("bad FTLC entry");
    }
};
#undef RUTIS_IMAGE_ABI
}
}
