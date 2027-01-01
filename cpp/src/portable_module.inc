// CMake backend. Each image is built in its own directory. No shell, no
// mutation of the project's build files, no reuse of a previous binary.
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

namespace rutis::detail {
namespace {
namespace fs=std::filesystem;
using Entry=int(*)(Module*);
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
        if (!fs::create_directory(path)) throw std::runtime_error("cannot stage C++ module");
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
    Entry compile(const std::string& src) {
        auto file=dir/"unit.cpp";
        auto output=dir/"module.dll";
        std::ofstream out(file);
        out.exceptions(std::ios::failbit|std::ios::badbit);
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
        out.close();
        unsigned limit=60000;
        if (auto setting=std::getenv("RUTIS_COMPILER_TIMEOUT_MS")) {
            std::string text(setting);
            auto end=text.data()+text.size();
            auto parsed=std::from_chars(text.data(),end,limit);
            if (parsed.ec!=std::errc{} || parsed.ptr!=end || !limit || limit>3600000)
                throw std::runtime_error("invalid RUTIS_COMPILER_TIMEOUT_MS");
        }
        auto env=std::getenv("RUTIS_CXX");
        fs::path cc=env ? env : RUTIS_CXX;
        if (!env && !fs::is_regular_file(cc)) cc=cc.filename();
#ifdef _WIN32
        if (cc.wstring().find(L'"')!=std::wstring::npos) throw std::runtime_error("invalid RUTIS_CXX");
        auto cmd=L"\""+cc.wstring()+L"\" ";
        if (cc.filename()=="cl.exe" || cc.filename()=="cl" || cc.filename()=="clang-cl.exe")
            cmd+=L"/nologo /std:c++20 /EHsc /LD unit.cpp /Fe:module.dll";
        else cmd+=L"-std=c++20 -shared -static unit.cpp -o module.dll";
        STARTUPINFOW startup{};
        startup.cb=sizeof(startup);
        PROCESS_INFORMATION pi{};
        ChildTree compiler;
        if (!CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW|CREATE_SUSPENDED,nullptr,dir.c_str(),&startup,&pi))
            throw std::runtime_error("cannot start C++ compiler, set RUTIS_CXX");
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
        handle=LoadLibraryW(output.c_str());
        if (!handle) throw std::runtime_error("cannot load C++ module");
        auto entry=std::bit_cast<Entry>(GetProcAddress(handle,"rutis_entry"));
#else
        std::vector<std::string> argv{cc.string(),"-std=c++20","-fPIC","-shared","-fvisibility=hidden",
                                      file.string(),"-o",output.string()};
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
        if (failed) throw std::runtime_error("cannot start C++ compiler, set RUTIS_CXX");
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
        handle=dlopen(output.c_str(),RTLD_NOW|RTLD_LOCAL);
        if (!handle) throw std::runtime_error(dlerror());
        auto entry=reinterpret_cast<Entry>(dlsym(handle,"rutis_entry"));
#endif
        if (!entry) throw std::runtime_error("missing C++ entry");
        return entry;
    }
};
}
const char* module_backend(){return "platform-cxx";}
Image compile_module(const std::string& source) {
    auto lib=std::make_shared<Library>();
    auto entry=lib->compile(source);
    return [lib,entry](Module& frame){
        if (!entry(&frame)) throw std::runtime_error("C++ module threw an exception");
    };
}
}
