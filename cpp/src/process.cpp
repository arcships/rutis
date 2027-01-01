#include "process.hpp"
#include "paths.hpp"
#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstdio>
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
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#ifndef __ftl_windows__
#include <signal.h>
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#include <spawn.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "job.hpp"
#include "capture.hpp"

namespace rutis {
using namespace std::chrono_literals;
#ifdef __APPLE__
namespace {
// Darwin has no parent-death signal. A pipe held only by the host guards
// a private process group, including a listener stuck outside its event loop.
// Start the group leader first: even a crash during fork cannot leave an
// unguarded runtime. The fixed command takes no plugin input or environment.
class DarwinGroup {
    int writer_=-1;
    pid_t leader_=-1;
public:
    void start() {
        int ends[2];
        if (pipe(ends)) throw std::runtime_error("cannot create runtime lifetime pipe");
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attr;
        bool files=posix_spawn_file_actions_init(&actions)==0;
        bool attrs=posix_spawnattr_init(&attr)==0;
        char sh[]="/bin/sh", option[]="-c", watch[]="read -r line || kill -KILL -- -$$";
        char* argv[]={sh,option,watch,nullptr};
        char* env[]={nullptr};
        pid_t pid=-1;
        bool ok=files && attrs && fcntl(ends[1],F_SETFD,FD_CLOEXEC)==0 &&
            !posix_spawn_file_actions_adddup2(&actions,ends[0],STDIN_FILENO) &&
            !posix_spawn_file_actions_addopen(&actions,STDOUT_FILENO,"/dev/null",O_WRONLY,0) &&
            !posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0) &&
            !posix_spawnattr_setpgroup(&attr,0) &&
            !posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_CLOEXEC_DEFAULT) &&
            !posix_spawn(&pid,sh,&actions,&attr,argv,env);
        if (files) posix_spawn_file_actions_destroy(&actions);
        if (attrs) posix_spawnattr_destroy(&attr);
        close(ends[0]);
        if (!ok) {
            close(ends[1]);
            throw std::runtime_error("cannot start runtime lifetime guard");
        }
        leader_=pid;
        writer_=ends[1];
    }
    pid_t id() const {return leader_;}
    void finish() {
        if (leader_<=0) return;
        // Normal retirement must not wait on a writer inherited by an
        // unrelated fork in the embedding application.
        kill(-leader_,SIGKILL);
        close(writer_);
        while (waitpid(leader_,nullptr,0)<0 && errno==EINTR) {}
        leader_=-1;
        writer_=-1;
    }
    ~DarwinGroup() {finish();}
};
}
#endif
#ifdef __linux__
namespace {
// Linux delivers PR_SET_PDEATHSIG when the parent *thread* exits. A short
// lived embedding worker can launch a runtime that must outlive the worker.
// Keep a common parent only while this process owns children. The worker
// handles fork only, never a handshake, a process wait or application work.
class ProcessParent {
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::packaged_task<pid_t()>> queue_;
    bool done_=false;
    std::thread worker_;
public:
    ProcessParent():worker_([this] {
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock,[this]{return done_ || !queue_.empty();});
            if (done_) return;
            auto task=std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            task();
            lock.lock();
        }
    }) {}
    ~ProcessParent() {
        {std::lock_guard lock(mutex_); done_=true;}
        ready_.notify_one();
        worker_.join();
    }
    static std::shared_ptr<ProcessParent> acquire() {
        static std::mutex gate;
        static std::weak_ptr<ProcessParent> current;
        std::lock_guard lock(gate);
        auto parent=current.lock();
        if (!parent) current=parent=std::make_shared<ProcessParent>();
        return parent;
    }
    pid_t run(std::packaged_task<pid_t()> task) {
        auto result=task.get_future();
        {std::lock_guard lock(mutex_);queue_.push_back(std::move(task));}
        ready_.notify_one();
        return result.get();
    }
};
}
#endif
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
    bool debugger=false;
    using Clock=std::chrono::steady_clock;
    Clock::time_point deadline=Clock::time_point::max();
    unsigned remaining(unsigned limit) const {
        auto left=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        return left<=0 ? 0 : left>limit ? limit : static_cast<unsigned>(left);
    }
#if defined(_WIN32) || defined(__ftl_windows__)
    std::filesystem::path image;
    detail::ChildTree tree;
    std::unique_ptr<detail::Capture> console;
    std::thread forwarder;
    std::atomic_bool done{false};
    detail::Capture* output(detail::Capture* probe,bool terminal) {
        if (probe) return probe;
        console=std::make_unique<detail::Capture>(true,terminal);
        return console.get();
    }
    void started() {
        if (!console) return;
        console->sent();
        if (!console->reader) {console.reset();return;}
        forwarder=std::thread([this] {
            try {
                char buffer[8192];
                for (;;) {
                    int n=console->read_some(buffer,sizeof(buffer));
                    if (n<0) break;
                    if (n>0) std::fwrite(buffer,1,n,stderr);
                    else if (done) break;
                    else std::this_thread::sleep_for(20ms);
                }
            } catch (...) {} // An unavailable terminal never owns runtime lifetime.
        });
    }
#endif
#ifdef __ftl_windows__
    void* process=nullptr;
    bool exited() const { return __k32_WaitForSingleObject(process,0)==0; }
#elif defined(_WIN32)
    HANDLE process = nullptr;
    bool exited() const { return WaitForSingleObject(process, 0) == WAIT_OBJECT_0; }
#else
#ifdef __linux__
    std::shared_ptr<ProcessParent> spawner;
#elif defined(__APPLE__)
    DarwinGroup group;
#endif
    pid_t process = -1;
    int status=0;
    bool exited() {
        if (process <= 0) return true;
        if (waitpid(process, &status, WNOHANG) != process) return false;
        process = -1;
#ifdef __APPLE__
        group.finish();
#endif
        return true;
    }
#endif
    bool finish() {
        bool graceful=true;
#if defined(_WIN32) || defined(__ftl_windows__)
        if (process && debugger) {
            unsigned debug_checks=150;
            while (!exited() && !tree.debugger_only(process,id) && remaining(10) && --debug_checks)
                std::this_thread::sleep_for(std::chrono::milliseconds(remaining(10)));
        }
#endif
#ifdef __ftl_windows__
        if (process) {
            if (__k32_WaitForSingleObject(process,debugger?0:remaining(1500))==258) {
                graceful=debugger && tree.debugger_only(process,id);
                __k32_TerminateProcess(process,graceful?0:1);
                __k32_WaitForSingleObject(process,remaining(1000));
            }
            __k32_CloseHandle(process);
            process=nullptr;
        }
#elif defined(_WIN32)
        if (process) {
            if (WaitForSingleObject(process, debugger?0:remaining(1500)) == WAIT_TIMEOUT) {
                graceful=debugger && tree.debugger_only(process,id);
                TerminateProcess(process, graceful?0:1);
                WaitForSingleObject(process, remaining(1000));
            }
            CloseHandle(process);
            process=nullptr;
        }
#else
        for (int i=0;i<75 && !exited() && remaining(20);++i) {
            // Headless Delve listens for a signal after the runtime exits.
            if (debugger && i==25) kill(process,SIGTERM);
            std::this_thread::sleep_for(std::chrono::milliseconds(remaining(20)));
        }
        if (process > 0) {
            graceful=false;
            if (debugger) kill(-process,SIGKILL);
            kill(process, SIGKILL);
            while (waitpid(process, nullptr, 0) < 0 && errno == EINTR) {}
            process=-1;
        }
#ifdef __APPLE__
        group.finish();
#endif
#endif
#if defined(_WIN32) || defined(__ftl_windows__)
        done=true;
        if (forwarder.joinable()) forwarder.join();
        console.reset();
#endif
        return graceful;
    }
    ~Impl() {
        finish();
#if defined(_WIN32) || defined(__ftl_windows__)
        if (!image.empty()) {
            std::error_code ec;
            std::filesystem::remove(image,ec);
            std::filesystem::remove(image.parent_path(),ec);
        }
#endif
    }

    void spawn(const RuntimeCommand& command, const std::string& address, const std::string& token,
               detail::Capture* capture=nullptr) {
        auto args=command.argv;
        bool terminal=!capture && command.terminal;
        debugger=!capture && !command.debugger.empty();
        if (debugger) {
            args.insert(args.begin()+1,"--");
            args.insert(args.begin(),command.debugger.begin(),command.debugger.end());
        }
        if (capture) args.push_back("--rutis-manifest");
        else args.insert(args.end(), {address, "--id", command.endpoint, "--peer", command.host});
#ifdef _WIN32
        std::wstring line;
        for (auto& arg : args) line += quote(wide(arg)) + L" ";
        if (!capture) line += quote(command.anchor.wstring());
        auto block = GetEnvironmentStringsW();
        if (!block) throw std::runtime_error("cannot get process environment");
        std::vector<std::wstring> env;
        for (auto p = block; *p; p += wcslen(p)+1) {
            if (!_wcsnicmp(p,L"RUTIS_DEBUG=",12)) continue;
            if (!_wcsnicmp(p,L"RUTIS_TOKEN_",12) || !_wcsnicmp(p,L"RUTIS_TOKEN=",12)) continue;
            if (!_wcsnicmp(p, L"RUTIS_CHANNEL_TOKEN=", 20) || !_wcsnicmp(p, L"RUTIS_DEV=", 10)) continue;
            if (!command.python_path.empty() && !_wcsnicmp(p, L"PYTHONPATH=", 11)) continue;
            env.emplace_back(p);
        }
        FreeEnvironmentStringsW(block);
        // Bind subsequent rows.load to the version described by rows.schema.
        env.push_back(L"RUTIS_DEV=1");
        if (!capture && command.debug) env.push_back(L"RUTIS_DEBUG=1");
        if (!capture) env.push_back(L"RUTIS_CHANNEL_TOKEN=" + wide(token));
        if (!command.python_path.empty()) env.push_back(L"PYTHONPATH=" + wide(command.python_path));
        std::sort(env.begin(), env.end(), [](auto& a, auto& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
        std::wstring vars;
        for (auto& var : env) { vars += var; vars += L'\0'; }
        auto log=output(capture,terminal);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
                CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED | (terminal?0:CREATE_NO_WINDOW) |
                EXTENDED_STARTUPINFO_PRESENT,vars.data(),
                command.cwd.c_str(),&log->startup.StartupInfo, &info))
            throw std::runtime_error("cannot start " + args.front() + " (Windows error " +
                                     std::to_string(GetLastError()) + ")");
        tree.start(info.hProcess,info.hThread);
        process = info.hProcess;
        id = info.dwProcessId;
        started();
#elif defined(__ftl_windows__)
        if (!capture) args.push_back(command.anchor.string());
        std::string line;
        for (auto& arg : args) line+=quoted_arg(arg);
        auto commandline=utf16(line.substr(1)), dir=utf16(command.cwd.string());
        std::vector<std::string> env;
        for (auto p=environ; *p; ++p) {
            if (!strncasecmp(*p,"RUTIS_DEBUG=",12)) continue;
            if (!strncasecmp(*p,"RUTIS_TOKEN_",12) || !strncasecmp(*p,"RUTIS_TOKEN=",12)) continue;
            if (!strncasecmp(*p,"RUTIS_CHANNEL_TOKEN=",20) || !strncasecmp(*p,"RUTIS_DEV=",10)) continue;
            if (!command.python_path.empty() && !strncasecmp(*p,"PYTHONPATH=",11)) continue;
            env.emplace_back(*p);
        }
        if (!capture) env.push_back("RUTIS_CHANNEL_TOKEN="+token);
        env.push_back("RUTIS_DEV=1");
        if (!capture && command.debug) env.push_back("RUTIS_DEBUG=1");
        if (!command.python_path.empty()) env.push_back("PYTHONPATH="+command.python_path);
        std::sort(env.begin(),env.end(),[](auto& a,auto& b){return strcasecmp(a.c_str(),b.c_str())<0;});
        std::u16string vars;
        for (auto& var : env) { vars+=utf16(var); vars+=u'\0'; }
        auto log=output(capture,terminal);
        struct Info { void* process; void* thread; unsigned pid,tid; } info{};
        constexpr unsigned unicode_env=0x400, new_process_group=0x200, suspended=4;
        if (!__k32_CreateProcessW(nullptr,reinterpret_cast<unsigned short*>(commandline.data()),nullptr,nullptr,1,
                unicode_env|new_process_group|suspended|(terminal?0x00080000:0x08080000),vars.data(),
                reinterpret_cast<const unsigned short*>(dir.c_str()),static_cast<void*>(&log->startup),&info))
            throw std::runtime_error("cannot start "+args.front()+" (Windows error "+
                                     std::to_string(__k32_GetLastError())+")");
        tree.start(info.process,info.thread);
        process=info.process;
        id=info.pid;
        started();
#else
        if (!capture) args.push_back(command.anchor.string());
        std::vector<char*> argv;
        for (auto& s : args) argv.push_back(s.data());
        argv.push_back(nullptr);
        // Build all mutable data before fork. A sibling worker may hold a
        // libc allocator or environment lock while the child is starting.
        std::vector<std::string> env;
        std::string search="/bin:/usr/bin";
#ifdef __APPLE__
        auto environment = *_NSGetEnviron();
#else
        auto environment = environ;
#endif
        for (auto p=environment; *p; ++p) {
            std::string entry=*p;
            if (entry.starts_with("RUTIS_DEBUG=") || entry.starts_with("RUTIS_TOKEN_") || entry.starts_with("RUTIS_TOKEN=") ||
                entry.starts_with("RUTIS_CHANNEL_TOKEN=") || entry.starts_with("RUTIS_DEV=") ||
                (!command.python_path.empty() && entry.starts_with("PYTHONPATH="))) continue;
            if (entry.starts_with("PATH=")) search=entry.substr(5);
            env.push_back(std::move(entry));
        }
        if (!capture) env.push_back("RUTIS_CHANNEL_TOKEN="+token);
        env.push_back("RUTIS_DEV=1");
        if (!capture && command.debug) env.push_back("RUTIS_DEBUG=1");
        if (!command.python_path.empty()) env.push_back("PYTHONPATH="+command.python_path);
        std::vector<char*> vars;
        for (auto& e : env) vars.push_back(e.data());
        vars.push_back(nullptr);
        std::vector<std::string> candidates;
        if (args.front().find('/')!=std::string::npos) candidates.push_back(args.front());
        else for (size_t offset=0;;) {
            auto end=search.find(':',offset);
            auto dir=search.substr(offset,end-offset);
            candidates.push_back((dir.empty()?".":dir)+"/"+args.front());
            if (end==search.npos) break;
            offset=end+1;
        }
        auto dir=command.cwd.c_str();
        pid_t group_id=0;
#ifdef __APPLE__
        if (!terminal && !capture) {
            group.start();
            group_id=group.id();
        }
#endif
        long max_fd=sysconf(_SC_OPEN_MAX);
        if (max_fd<0) max_fd=65536;
#ifdef __linux__
        const auto parent=getpid();
#endif
        auto launch=[&]() -> pid_t {
            auto pid=fork();
            if (pid) return pid;
#ifdef __linux__
            if (prctl(PR_SET_PDEATHSIG,SIGKILL)!=0 || getppid()!=parent) _exit(126);
#endif
            if ((!terminal && setpgid(0,group_id)) || chdir(dir)) _exit(126);
            auto nullfd=open("/dev/null",O_RDWR);
            if (nullfd<0 || (terminal ? fcntl(STDIN_FILENO,F_SETFD,0) : dup2(nullfd,STDIN_FILENO))<0) _exit(126);
            if (fcntl(STDERR_FILENO,F_GETFD)<0 && dup2(nullfd,STDERR_FILENO)<0) _exit(126);
            if (dup2(capture?capture->writer:STDERR_FILENO,STDOUT_FILENO)<0 ||
                fcntl(STDOUT_FILENO,F_SETFD,0)<0) _exit(126);
            // Never inherit the embedding application's descriptors, even
            // when an unrelated library has forgotten FD_CLOEXEC.
#if defined(__linux__) && defined(SYS_close_range)
            if (syscall(SYS_close_range,3u,~0u,0u)<0)
#endif
                for (long fd=3;fd<max_fd;++fd) close(static_cast<int>(fd));
            for (const auto& path : candidates) {
                execve(path.c_str(),argv.data(),vars.data());
                if (errno!=ENOENT && errno!=ENOTDIR && errno!=EACCES) _exit(126);
            }
            _exit(127);
        };
#ifdef __linux__
        spawner=ProcessParent::acquire();
        process=spawner->run(std::packaged_task<pid_t()>(launch));
#else
        process=launch();
#endif
        if (process<0) throw std::runtime_error("fork failed");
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
std::string ChildProcess::manifest(const RuntimeCommand& cmd,std::chrono::milliseconds timeout) {
    detail::Capture output;
    Impl child;
    child.deadline=Impl::Clock::now()+timeout;
    child.spawn(cmd,{},{},&output);
    output.sent();
#if !defined(_WIN32) && !defined(__ftl_windows__)
    struct Group {
        pid_t id;
        ~Group(){if (id>0) kill(-id,SIGKILL);}
    } group{child.process};
#endif
    std::string result;
    char block[32768];
    bool eof=false;
    for (;;) {
        if (Impl::Clock::now()>=child.deadline) throw std::runtime_error("manifest timed out: "+cmd.endpoint);
        int got=eof ? -1 : output.read_some(block,sizeof(block));
        if (got<0) eof=true;
        if (got>0) {
            if (result.size()+size_t(got)>16*1024*1024) {
                child.deadline=Impl::Clock::now();
                throw std::runtime_error("manifest exceeds 16 MiB: "+cmd.endpoint);
            }
            result.append(block,size_t(got));
        } else if (eof && child.exited()) break;
        else std::this_thread::sleep_for(1ms);
    }
#ifdef __ftl_windows__
    unsigned code=0;
    bool ok=probe_exit(child.process,&code) && !code;
#elif defined(_WIN32)
    DWORD code=0;
    bool ok=GetExitCodeProcess(child.process,&code) && !code;
#else
    bool ok=WIFEXITED(child.status) && WEXITSTATUS(child.status)==0;
#endif
    if (!ok) throw std::runtime_error("manifest command failed: "+cmd.endpoint);
    return result;
}
ChildProcess::~ChildProcess() = default;
void ChildProcess::stop_by(std::chrono::steady_clock::time_point until) { impl_->deadline=until; }
bool ChildProcess::finish() { return impl_->finish(); }
bool ChildProcess::exited() { return impl_->exited(); }
unsigned long ChildProcess::pid() const { return impl_->id; }
} // namespace rutis
