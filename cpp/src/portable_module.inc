// CMake backend. Each image is built in its own directory. No shell, no
// mutation of project files, no persistent cache. Only self-contained FTLC
// functions can be reused across generations of the same module.
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <random>
#include <chrono>
#include <charconv>
#include <thread>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <bit>
#include <windows.h>
#include "job.hpp"
#else
#include <dlfcn.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <cerrno>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

#ifdef RUTIS_BUNDLED_FTLC
#include <map>
#include "ftlc_image.inc"
#endif
namespace rutis::detail {
namespace {
namespace fs=std::filesystem;
using Entry=int(*)(Module*);
#ifdef RUTIS_BUNDLED_FTLC
// Each compile gets a private snapshot. A late result can evict a newer
// snapshot but cannot change the active image or skip a key comparison.
struct NativeCache {
    std::mutex mutex;
    std::map<std::string,std::string> modules;
    void stage(const std::string& key,const fs::path& dir) {
        std::ofstream out(dir/"module.bin.prev",std::ios::binary);
        std::lock_guard guard(mutex);
        auto found=modules.find(key);
        if (found!=modules.end()) out<<found->second;
    }
    void record(const std::string& key,const fs::path& dir) {
        auto file=dir/"module.bin.cache";
        std::error_code ec;
        auto size=fs::file_size(file,ec);
        if (ec || !size || size>1024*1024) return;
        std::string bytes(static_cast<size_t>(size),'\0');
        if (!std::ifstream(file,std::ios::binary).read(bytes.data(),static_cast<std::streamsize>(size))) return;
        std::lock_guard guard(mutex);
        if (modules.size()>=8 && !modules.contains(key)) modules.erase(modules.begin());
        modules[key]=std::move(bytes);
    }
};
NativeCache cache;
#endif
struct Library {
    fs::path dir;
#ifdef _WIN32
    HMODULE handle=nullptr;
#else
    void* handle=nullptr;
#endif
    Library() {
        std::random_device rnd;
        auto path=fs::temp_directory_path()/("rutis-"+std::to_string(rnd())+"-"+std::to_string(rnd()));
#if defined(RUTIS_BUNDLED_FTLC) && !defined(_WIN32)
        if (mkdir(path.c_str(),0700))
#else
        if (!fs::create_directory(path))
#endif
            throw std::runtime_error("cannot stage C++ module");
        dir=path;
    }
    ~Library() {
#ifdef _WIN32
        if (handle) FreeLibrary(handle);
#else
        if (handle) dlclose(handle);
#endif
        std::error_code ec;
        fs::remove_all(dir,ec);
    }
#ifdef RUTIS_BUNDLED_FTLC
    void compile(const std::string& src, NativeImage& image,const std::string& key) {
#else
    Entry compile(const std::string& src) {
#endif
        auto file=dir/"unit.cpp";
#ifdef RUTIS_BUNDLED_FTLC
        auto output=dir/"module.bin";
        cache.stage(key,dir);
#else
        auto output=dir/"module.dll";
#endif
        std::ofstream out(file);
        out.exceptions(std::ios::failbit|std::ios::badbit);
#ifdef RUTIS_BUNDLED_FTLC
        out<<"#define RUTIS_IMAGE\n"<<module_sdk<<'\n'<<src<<R"cpp(
extern "C" __attribute__((export_name("rutis_entry")))
long long rutis_apply(int lo,int hi,int,int) {
    auto ptr=(unsigned long long)(unsigned)lo | ((unsigned long long)(unsigned)hi<<32);
    plugin(*reinterpret_cast<rutis::Module*>(ptr));
    return 1;
}
)cpp";
#else
        out<<module_sdk<<'\n'<<src<<R"cpp(
#ifdef _WIN32
#define RUTIS_EXPORT __declspec(dllexport)
#else
#define RUTIS_EXPORT __attribute__((visibility("default")))
#endif
extern "C" RUTIS_EXPORT int rutis_entry(rutis::Module* m) noexcept {
    try { plugin(*m); return 1; } catch (...) {return 0;}
}
)cpp";
#endif
        out.close();
        unsigned limit=60000;
        if (auto setting=std::getenv("RUTIS_COMPILER_TIMEOUT_MS")) {
            std::string text(setting);
            auto end=text.data()+text.size();
            auto parsed=std::from_chars(text.data(),end,limit);
            if (parsed.ec!=std::errc{} || parsed.ptr!=end || !limit || limit>3600000)
                throw std::runtime_error("invalid RUTIS_COMPILER_TIMEOUT_MS");
        }
#ifdef RUTIS_BUNDLED_FTLC
        auto cc=ftlc_path();
#else
        auto env=std::getenv("RUTIS_CXX");
        fs::path cc=env ? env : RUTIS_CXX;
        if (!env && !fs::is_regular_file(cc)) cc=cc.filename();
#endif
#ifdef _WIN32
        if (cc.wstring().find(L'"')!=std::wstring::npos) throw std::runtime_error("invalid RUTIS_CXX");
        auto cmd=L"\""+cc.wstring()+L"\" ";
#ifdef RUTIS_BUNDLED_FTLC
        for (auto flag : module_flags) {
            cmd.append(flag,flag+std::strlen(flag));
            cmd+=L' ';
        }
        cmd+=L"unit.cpp -o module.bin";
#else
        if (cc.filename()=="cl.exe" || cc.filename()=="cl" || cc.filename()=="clang-cl.exe")
            cmd+=L"/nologo /std:c++20 /EHsc /LD unit.cpp /Fe:module.dll";
        else cmd+=L"-std=c++20 -shared -static unit.cpp -o module.dll";
#endif
        STARTUPINFOW startup{};
        startup.cb=sizeof(startup);
        PROCESS_INFORMATION pi{};
        ChildTree compiler;
        if (!CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW|CREATE_SUSPENDED,nullptr,dir.c_str(),&startup,&pi))
            throw std::runtime_error("cannot start C++ compiler");
        compiler.start(pi.hProcess,pi.hThread);
        DWORD rc=1;
        auto status=WaitForSingleObject(pi.hProcess,limit);
        if (status!=WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess,1);
            CloseHandle(pi.hProcess);
            throw std::runtime_error(status==WAIT_TIMEOUT ? "C++ compiler timed out" : "compiler wait failed");
        }
        GetExitCodeProcess(pi.hProcess,&rc);
        CloseHandle(pi.hProcess);
        if (rc) throw std::runtime_error("compile-error");
#ifndef RUTIS_BUNDLED_FTLC
        handle=LoadLibraryW(output.c_str());
        if (!handle) throw std::runtime_error("cannot load C++ module");
        auto entry=std::bit_cast<Entry>(GetProcAddress(handle,"rutis_entry"));
#endif
#else
#ifdef RUTIS_BUNDLED_FTLC
        std::vector<std::string> argv{cc.string()};
        for (auto flag : module_flags) argv.emplace_back(flag);
        argv.insert(argv.end(),{file.string(),"-o",output.string()});
#else
        std::vector<std::string> argv{cc.string(),"-std=c++20","-fPIC","-shared","-fvisibility=hidden",
                                      file.string(),"-o",output.string()};
#endif
        std::vector<char*> ptrs;
        for (auto& arg : argv) ptrs.push_back(arg.data());
        ptrs.push_back(nullptr);
        pid_t pid{};
#ifdef __APPLE__
        auto environment=*_NSGetEnviron();
#else
        auto environment=environ;
#endif
        posix_spawnattr_t attr;
        if (posix_spawnattr_init(&attr)) throw std::runtime_error("compiler attributes failed");
        auto failed=posix_spawnattr_setpgroup(&attr,0) || posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP) ||
                    posix_spawnp(&pid,cc.c_str(),nullptr,&attr,ptrs.data(),environment);
        posix_spawnattr_destroy(&attr);
        if (failed) throw std::runtime_error("cannot start C++ compiler");
        int rc=0;
        auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(limit);
        for (;;) {
            auto result=waitpid(pid,&rc,WNOHANG);
            if (result==pid) break;
            if (result<0 && errno!=EINTR) throw std::runtime_error("compiler wait failed");
            if (std::chrono::steady_clock::now()>=deadline) {
                kill(-pid,SIGKILL);
                while (waitpid(pid,&rc,0)<0 && errno==EINTR) {}
                throw std::runtime_error("C++ compiler timed out");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!WIFEXITED(rc) || WEXITSTATUS(rc)) throw std::runtime_error("compile-error");
#ifndef RUTIS_BUNDLED_FTLC
        handle=dlopen(output.c_str(),RTLD_NOW|RTLD_LOCAL);
        if (!handle) throw std::runtime_error(dlerror());
        auto entry=reinterpret_cast<Entry>(dlsym(handle,"rutis_entry"));
#endif
#endif
#ifdef RUTIS_BUNDLED_FTLC
        image.load(output);
        cache.record(key,dir);
#else
        if (!entry) throw std::runtime_error("missing C++ entry");
        return entry;
#endif
    }
};
}
#ifdef RUTIS_BUNDLED_FTLC
const char* module_backend(){return "ftlc-native";}
Image compile_module(const std::string& source,const std::string& key) {
    auto image=std::make_shared<NativeImage>();
    Library{}.compile(source,*image,key);
    return [image](Module& frame){image->apply(frame);};
}
#else
const char* module_backend(){return "platform-cxx";}
Image compile_module(const std::string& source,const std::string&) {
    auto lib=std::make_shared<Library>();
    auto entry=lib->compile(source);
    return [lib,entry](Module& frame){
        if (!entry(&frame)) throw std::runtime_error("C++ module threw an exception");
    };
}
#endif
}
