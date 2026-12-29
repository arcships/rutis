#include "process.hpp"
#include "paths.hpp"
#include <algorithm>
#include <chrono>
#include <thread>
#include <stdexcept>
#ifdef __ftl_windows__
// FTLC's posix_spawnp currently ignores POSIX_SPAWN_SETPGROUP on Windows.
// Use the same kernel32 imports as its runtime for a separate console group.
extern "C" {
int __k32_CreateProcessW(const unsigned short*,unsigned short*,void*,void*,int,unsigned,void*,const unsigned short*,void*,void*);
int __k32_MultiByteToWideChar(unsigned,unsigned,const char*,int,unsigned short*,int);
int __k32_CloseHandle(void*);
unsigned __k32_WaitForSingleObject(void*,unsigned);
int __k32_TerminateProcess(void*,unsigned);
unsigned __k32_GetLastError();
}
#include <strings.h>
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#ifndef __ftl_windows__
#include <signal.h>
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#endif
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace rutis {
using namespace std::chrono_literals;
#ifdef __ftl_windows__
namespace {
std::u16string utf16(const std::string& s) {
    if (s.empty()) return {};
    std::u16string result(s.size(),u'\0');
    auto n=__k32_MultiByteToWideChar(65001,8,s.data(),static_cast<int>(s.size()),reinterpret_cast<unsigned short*>(result.data()),static_cast<int>(result.size()));
    if (!n) throw std::runtime_error("invalid UTF-8 runtime argument");
    result.resize(n);
    return result;
}
std::string quoted_arg(const std::string& arg) {
    std::string s=" \"";
    unsigned slashes=0;
    for (auto c : arg) {
        if (c=='\\') { ++slashes; continue; }
        s.append(c=='"' ? 2*slashes+1 : slashes,'\\');
        slashes=0;
        s+=c;
    }
    return s.append(2*slashes,'\\')+"\"";
}
}
#endif
#ifdef _WIN32
namespace {
std::wstring wide(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end())).wstring();
}
std::wstring quote(const std::wstring& arg) {
    std::wstring s = L"\"";
    unsigned slashes = 0;
    for (auto ch : arg) {
        if (ch == L'\\') { ++slashes; continue; }
        s.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        s += ch;
        slashes = 0;
    }
    return s.append(2 * slashes, L'\\') + L"\"";
}

} // namespace
#endif
struct ChildProcess::Impl {
    unsigned long id = 0;
#if defined(_WIN32) || defined(__ftl_windows__)
    std::filesystem::path image;
#endif
#ifdef __ftl_windows__
    void* process=nullptr;
    bool exited() const { return __k32_WaitForSingleObject(process,0)==0; }
#elif defined(_WIN32)
    HANDLE process = nullptr;
    bool exited() const { return WaitForSingleObject(process, 0) == WAIT_OBJECT_0; }
#else
    pid_t process = -1;
    bool exited() {
        if (process <= 0) return true;
        int status;
        if (waitpid(process, &status, WNOHANG) != process) return false;
        process = -1;
        return true;
    }
#endif
    ~Impl() {
#ifdef __ftl_windows__
        if (process) {
            if (__k32_WaitForSingleObject(process,1500)==258) {
                __k32_TerminateProcess(process,1);
                __k32_WaitForSingleObject(process,1000);
            }
            __k32_CloseHandle(process);
        }
#elif defined(_WIN32)
        if (process) {
            if (WaitForSingleObject(process, 1500) == WAIT_TIMEOUT) {
                TerminateProcess(process, 1);
                WaitForSingleObject(process, 1000);
            }
            CloseHandle(process);
        }
#else
        for (int i = 0; i < 75 && !exited(); ++i) std::this_thread::sleep_for(20ms);
        if (process > 0) {
            kill(process, SIGKILL);
            while (waitpid(process, nullptr, 0) < 0 && errno == EINTR) {}
        }
#endif
#if defined(_WIN32) || defined(__ftl_windows__)
        if (!image.empty()) {
            std::error_code ec;
            std::filesystem::remove(image,ec);
            std::filesystem::remove(image.parent_path(),ec);
        }
#endif
    }

    void spawn(const RuntimeCommand& command, const std::string& address, const std::string& token) {
        auto args = command.argv;
        args.insert(args.end(), {address, "--id", command.endpoint, "--peer", command.host});
#ifdef _WIN32
        std::wstring line;
        for (auto& arg : args) line += quote(wide(arg)) + L" ";
        line += quote(command.anchor.wstring());
        auto block = GetEnvironmentStringsW();
        if (!block) throw std::runtime_error("cannot get process environment");
        std::vector<std::wstring> env;
        for (auto p = block; *p; p += wcslen(p)+1) {
            if (!_wcsnicmp(p,L"RUTIS_TOKEN_",12) || !_wcsnicmp(p,L"RUTIS_TOKEN=",12)) continue;
            if (!_wcsnicmp(p, L"RUTIS_CHANNEL_TOKEN=", 20) || !_wcsnicmp(p, L"RUTIS_DEV=", 10)) continue;
            if (!command.python_path.empty() && !_wcsnicmp(p, L"PYTHONPATH=", 11)) continue;
            env.emplace_back(p);
        }
        FreeEnvironmentStringsW(block);
        // Bind subsequent rows.load to the version described by rows.schema.
        env.push_back(L"RUTIS_DEV=1");
        env.push_back(L"RUTIS_CHANNEL_TOKEN=" + wide(token));
        if (!command.python_path.empty()) env.push_back(L"PYTHONPATH=" + wide(command.python_path));
        std::sort(env.begin(), env.end(), [](auto& a, auto& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
        std::wstring vars;
        for (auto& var : env) { vars += var; vars += L'\0'; }
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE,
                CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP, vars.data(),
                command.cwd.c_str(), &startup, &info))
            throw std::runtime_error("cannot start " + args.front() + " (Windows error " +
                                     std::to_string(GetLastError()) + ")");
        CloseHandle(info.hThread);
        process = info.hProcess;
        id = info.dwProcessId;
#elif defined(__ftl_windows__)
        args.push_back(command.anchor.string());
        std::string line;
        for (auto& arg : args) line+=quoted_arg(arg);
        auto commandline=utf16(line.substr(1)), dir=utf16(command.cwd.string());
        std::vector<std::string> env;
        for (auto p=environ; *p; ++p) {
            if (!strncasecmp(*p,"RUTIS_TOKEN_",12) || !strncasecmp(*p,"RUTIS_TOKEN=",12)) continue;
            if (!strncasecmp(*p,"RUTIS_CHANNEL_TOKEN=",20) || !strncasecmp(*p,"RUTIS_DEV=",10)) continue;
            if (!command.python_path.empty() && !strncasecmp(*p,"PYTHONPATH=",11)) continue;
            env.emplace_back(*p);
        }
        env.push_back("RUTIS_CHANNEL_TOKEN="+token);
        env.push_back("RUTIS_DEV=1");
        if (!command.python_path.empty()) env.push_back("PYTHONPATH="+command.python_path);
        std::sort(env.begin(),env.end(),[](auto& a,auto& b){return strcasecmp(a.c_str(),b.c_str())<0;});
        std::u16string vars;
        for (auto& var : env) { vars+=utf16(var); vars+=u'\0'; }
        // STARTUPINFOW with no inherited handles, x64 ABI.
        struct alignas(8) Startup { unsigned cb; char unused[100]; } startup{104,{}};
        struct Info { void* process; void* thread; unsigned pid,tid; } info{};
        constexpr unsigned unicode_env=0x400, new_process_group=0x200;
        if (!__k32_CreateProcessW(nullptr,reinterpret_cast<unsigned short*>(commandline.data()),nullptr,nullptr,0,
                unicode_env|new_process_group,vars.data(),reinterpret_cast<const unsigned short*>(dir.c_str()),&startup,&info))
            throw std::runtime_error("cannot start "+args.front()+" (Windows error "+
                                     std::to_string(__k32_GetLastError())+")");
        __k32_CloseHandle(info.thread);
        process=info.process;
        id=info.pid;
#else
        args.push_back(command.anchor.string());
        std::vector<char*> argv;
        for (auto& s : args) argv.push_back(s.data());
        argv.push_back(nullptr);
        std::vector<std::string> secrets;
#ifdef __APPLE__
        auto environment = *_NSGetEnviron();
#else
        auto environment = environ;
#endif
        for (auto p=environment; *p; ++p) {
            std::string entry=*p;
            if (entry.starts_with("RUTIS_TOKEN_") || entry.starts_with("RUTIS_TOKEN="))
                secrets.push_back(entry.substr(0,entry.find('=')));
        }
        process = fork();
        if (process < 0) throw std::runtime_error("fork failed");
        if (!process) {
            setpgid(0, 0);
            for (auto& key : secrets) unsetenv(key.c_str());
            auto nullfd = open("/dev/null",O_RDONLY);
            if (nullfd<0 || dup2(nullfd,STDIN_FILENO)<0) _exit(126);
            if (nullfd!=STDIN_FILENO) close(nullfd);
            if (chdir(command.cwd.c_str()) || setenv("RUTIS_DEV","1",1) || setenv("RUTIS_CHANNEL_TOKEN", token.c_str(), 1))
                _exit(126);
            if (!command.python_path.empty() && setenv("PYTHONPATH", command.python_path.c_str(), 1))
                _exit(126);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        id = static_cast<unsigned long>(process);
#endif
    }
};


ChildProcess::ChildProcess(const RuntimeCommand& command, const std::string& address, const std::string& token,
                           const std::string& image_id)
    : impl_(std::make_unique<Impl>()) {
#if defined(_WIN32) || defined(__ftl_windows__)
    // A running Windows executable cannot be replaced. Keep the watched
    // artifact writable and give each generation an independent lifetime.
    if (!image_id.empty()) {
        namespace fs=std::filesystem;
        auto dir=detail::path_of(detail::utf8(fs::temp_directory_path()))/("rutis-rust-"+image_id);
        if (!fs::create_directory(dir)) throw std::runtime_error("cannot stage Rust plugin");
        impl_->image=dir/"plugin.exe";
        auto staged=command;
        std::error_code ec;
        if (!fs::copy_file(detail::path_of(command.argv.at(0)),impl_->image,ec))
            throw std::runtime_error("cannot copy Rust plugin: "+command.argv.at(0));
        staged.argv[0]=detail::utf8(impl_->image);
        impl_->spawn(staged,address,token);
        return;
    }
#else
    (void)image_id;
#endif
    impl_->spawn(command,address,token);
}
ChildProcess::~ChildProcess() = default;
bool ChildProcess::exited() { return impl_->exited(); }
unsigned long ChildProcess::pid() const { return impl_->id; }
} // namespace rutis
