#include <rutis/host.hpp>
#include "reload.hpp"
#ifdef RUTIS_RESIDENT
#include "watch.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cmath>
#include <cstdlib>
#ifdef _WIN32
#include <mutex>
#include <condition_variable>
#include <thread>
#else
#include <sys/time.h>
#endif
#include <fstream>
#include <iostream>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>
#endif

#include "upgrade.hpp"

#ifdef RUTIS_PROJECT
extern "C" void rutis_project_start();
extern "C" void rutis_project_tick();
extern "C" bool rutis_project_command(const char*, size_t);
extern "C" int rutis_project_input(char*,unsigned);
#endif

namespace fs = std::filesystem;
using namespace rutis;
using namespace std::chrono_literals;
namespace {
volatile std::sig_atomic_t stopping = 0;
volatile std::sig_atomic_t reloading = 0;
void stop(int) {
    if (stopping) std::_Exit(2);
    stopping = 1;
}
std::chrono::milliseconds shutdown_timeout{10000};
void set_timeout(const std::string& text) {
    char* end=nullptr;
    auto seconds=std::strtod(text.c_str(),&end);
    if (*end || !std::isfinite(seconds) || seconds<=0 || seconds>9e12)
        throw std::runtime_error("--shutdown-timeout: expected seconds above 0");
    shutdown_timeout=std::chrono::milliseconds(std::max<int64_t>(1,static_cast<int64_t>(seconds*1000)));
#ifdef _WIN32
    _putenv_s("RUTIS_SHUTDOWN_TIMEOUT",text.c_str());
#else
    setenv("RUTIS_SHUTDOWN_TIMEOUT",text.c_str(),1);
#endif
}
// A cleanup may block inside a plugin or while waiting for the transport.
// This watchdog never touches host state or runs a cleanup a second time.
void finish(Host& host) {
#ifndef _WIN32
    // The CLI owns the process timer. Keep this out of the embedding API.
    auto expired=[](int) {
        constexpr char message[]="rutis-host: shutdown timed out\n";
        (void)::write(STDERR_FILENO,message,sizeof(message)-1);
        std::_Exit(2);
    };
    std::signal(SIGALRM,expired);
    itimerval timer{};
    timer.it_value.tv_sec=shutdown_timeout.count()/1000;
    timer.it_value.tv_usec=shutdown_timeout.count()%1000*1000;
    if (::setitimer(ITIMER_REAL,&timer,nullptr)!=0)
        throw std::runtime_error("cannot set shutdown timer");
    struct Cancel {
        ~Cancel() {
            itimerval disabled{};
            ::setitimer(ITIMER_REAL,&disabled,nullptr);
        }
    } cancel;
    host.shutdown();
#else
    std::mutex mutex;
    std::condition_variable ready;
    bool done=false;
    std::thread deadline([&] {
        std::unique_lock lock(mutex);
        if (!ready.wait_for(lock,shutdown_timeout,[&]{return done;})) {
            std::cerr << "rutis-host: shutdown timed out\n" << std::flush;
            std::_Exit(2);
        }
    });
    std::exception_ptr error;
    try { host.shutdown(); } catch (...) { error=std::current_exception(); }
    { std::lock_guard lock(mutex); done=true; }
    ready.notify_all();
    deadline.join();
    if (error) std::rethrow_exception(error);
#endif
}
const char usage[] =
    "rutis-host (C++ / protocol 5)\n"
    "  rutis-host check [rutis.json] [--strict] [--json]\n"
    "  rutis-host run [rutis.json] [--watch-config] [--stdio] [--wait-ready] [--shutdown-timeout seconds]\n"
    "  rutis-host dev [dir] [--stdio]\n"
#ifdef RUTIS_RESIDENT
    "  rutis-host-ftlc dev [dir] --resident [--stdio] (trusted C++ files only)\n"
#endif
#ifdef RUTIS_PROJECT
    "  rutis-project dev [dir] --project [--stdio] (trusted local cpp/ tree)\n"
#endif
    "  rutis-host invoke <service.method> '[args]' [rutis.json]\n";

Json invoke(Host& host, const std::string& target, const Json& args) {
    auto dot = target.rfind('.');
    if (dot == std::string::npos || !dot || dot+1 == target.size())
        throw std::runtime_error("expected service.method");
    return host.call(target.substr(0,dot),target.substr(dot+1),args);
}

int check(Host& host, const fs::path& file, bool strict, bool json) {
    auto report = host.check(file);
    bool failed = false;
    for (auto& row : report) {
        auto id = row.at("id").get<std::string>();
        auto name = row.at("name").get<std::string>();
        std::string result = "ok";
        if (!row.at("missing").empty()) {
            auto missing = row.at("missing").at(0).get<std::string>();
            result = "cannot run: nothing provides " + missing;
            failed=true;
        } else if (!row.at("dynamic").empty()) {
            auto name = row.at("dynamic").at(0).get<std::string>();
            result = "possibly provided at runtime: " + name;
            if (strict) failed=true;
        } else if (!row.at("blocked").empty()) {
            result = "cannot run: blocked by " + row.at("blocked").at(0).get<std::string>();
            failed=true;
        }
        if (strict && !row.at("warnings").empty()) failed=true;
        row["result"] = result;
        if (!json) {
            std::cout << id << " (" << name << "): " << result << '\n';
            for (auto key : {"inject","provides","config"}) std::cout << "  " << key << ": " << row.at(key) << '\n';
        }
    }
    if (json) std::cout << report.dump(2) << '\n';
    return failed ? 1 : 0;
}

// Nonblocking line input keeps timer and service traffic moving while the
// controller is idle. No worker can outlive shutdown or inherit a host lock.
struct Input {
    std::string pending;
    bool take(std::string& line) {
        auto end=pending.find('\n');
        if (end==pending.npos) {
            char block[8192];
#ifdef _WIN32
            HANDLE input=GetStdHandle(STD_INPUT_HANDLE);
            DWORD available=0, size=0;
            auto type=GetFileType(input);
            if (type==FILE_TYPE_PIPE) {
                if (!PeekNamedPipe(input,nullptr,0,nullptr,&available,nullptr)) { stopping=1; return false; }
                if (!available) return false;
            } else if (type==FILE_TYPE_CHAR) {
                INPUT_RECORD events[128];
                if (!PeekConsoleInputW(input,events,128,&available)) { stopping=1; return false; }
                bool complete=false;
                for (DWORD i=0;i<available;++i)
                    if (events[i].EventType==KEY_EVENT && events[i].Event.KeyEvent.uChar.UnicodeChar==L'\r')
                        complete=true;
                if (!complete) return false;
            }
            if (!ReadFile(input,block,sizeof(block),&size,nullptr)) size=0;
#else
            ssize_t size=-2;
#ifdef RUTIS_PROJECT
            size=rutis_project_input(block,sizeof(block));
            if (size==-1) return false;
#endif
            if (size==-2) {
                pollfd fd{STDIN_FILENO,POLLIN,0};
                if (::poll(&fd,1,0)<=0) return false;
                size=::read(STDIN_FILENO,block,sizeof(block));
                if (size<0 && errno==EINTR) return false;
            }
#endif
            if (size<=0) { stopping=1; return false; }
            pending.append(block,size);
            if (pending.size()>16*1024*1024) throw std::runtime_error("command exceeds 16 MiB");
            end=pending.find('\n');
            if (end==pending.npos) return false;
        }
        line=pending.substr(0,end);
        pending.erase(0,end+1);
        return true;
    }
};
void reply(const Json& result) { std::cout << "rutis> " << result.dump() << std::endl; }
struct Tickets {
    std::map<std::string,std::shared_ptr<const Core::Call>> pending;
    uint64_t serial=0;
    Json start(Host& host,const Json& command) {
        auto target=command.at("target").text();
        auto dot=target.rfind('.');
        if (dot==target.npos || !dot || dot+1==target.size()) throw std::runtime_error("expected async service.method");
        if (pending.size()>=256) throw std::runtime_error("too many pending tickets");
        auto key=std::to_string(++serial);
        pending[key]=host.call_async(target.substr(0,dot),target.substr(dot+1),command.value("args",Json::array()));
        return key;
    }
    Json result(const std::string& key) {
        auto it=pending.find(key);
        if (it==pending.end()) throw std::runtime_error("unknown ticket");
        if (!it->second->done.load()) return {{"done",false}};
        auto call=it->second;
        pending.erase(it);
        return {{"done",true},{"value",call->get()}};
    }
};
void request(Host& host, const fs::path& file, const std::string& line,Tickets& tickets) {
    try {
        auto command = Json::parse(line);
        auto op = command.at("op").get<std::string>();
        Json value;
        if (op=="status") value = host.status();
        else if (op=="inspect") value=host.inspect();
        else if (op=="start") value=tickets.start(host,command);
        else if (op=="result") value=tickets.result(command.at("ticket").text());
        else if (op=="call" && command.contains("instance"))
            value=host.call_instance(command.at("instance").text(),command.at("service").text(),
                                     command.at("method").text(),command.value("args",Json::array()));
        else if (op=="call") value = invoke(host,command.at("target").text(),command.value("args",Json::array()));
        else if (op=="reload") { host.load(file,command.value("refresh",Names{})); value=host.status(); }
        else if (op=="shutdown") stopping=1;
        else throw std::runtime_error("unknown operation " + op);
        reply({{"ok",true},{"value",value}});
    } catch (const std::exception& e) { reply({{"ok",false},{"error",e.what()}}); }
}

// MinGW's last_write_time can round a Windows FILETIME to whole seconds.
// Preserve its 100 ns ticks so a same-size edit in the same second is seen.
using Stamps = std::map<fs::path, std::pair<uint64_t, Names>>;
uint64_t stamp(const fs::path& path) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&info)) return 0;
    auto time = info.ftLastWriteTime;
    return (uint64_t(time.dwHighDateTime)<<32) | time.dwLowDateTime;
#else
    std::error_code error;
    auto time = fs::last_write_time(path,error);
    return error ? 0 : static_cast<uint64_t>(time.time_since_epoch().count());
#endif
}
Stamps watched(Host& host, const fs::path& file, bool dev) {
    Stamps files;
    files[file].first = stamp(file);
    if (!dev) return files;
    for (auto& [path,ids] : host.sources()) files[path] = {stamp(path),ids};
    return files;
}

// load() intentionally returns with slow native plugins still starting.
// A one-shot invocation only needs its target. Cold validation needs every
// startup result. Keep the embedding and ordinary dev loops nonblocking.
void await_startup(Host& host, const std::string& target={}) {
    auto deadline=std::chrono::steady_clock::now()+10s;
    for (;;) {
        auto status=host.status();
        if (!target.empty() && status.at("services").contains(target)) return;
        bool pending=false;
        for (auto& [id,row] : status.at("rows").items()) {
            auto state=row.at("state").text();
            if (state=="starting") pending=true;
            if (target.empty() && state=="failed")
                throw std::runtime_error(id+": "+row.at("error").text());
        }
        if (!pending) return;
        if (stopping || std::chrono::steady_clock::now()>=deadline)
            throw std::runtime_error("startup timed out");
        host.poll(10ms);
    }
}

int run(Host& host, const fs::path& file, bool watch, bool dev, bool stdio, bool wait_ready,
        const std::function<void()>& watch_native) {
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
#if defined(SIGPIPE) && !defined(__ftl_windows__)
    // TLS may write an alert to a connection that has already gone away.
    std::signal(SIGPIPE,SIG_IGN);
#endif
#ifdef SIGHUP
    std::signal(SIGHUP, stop);
#endif
#ifdef __ftl_windows__
    // The FTLC POSIX shim maps the Windows console break event to SIGQUIT.
    std::signal(SIGQUIT, stop);
#endif
#ifdef SIGBREAK
    std::signal(SIGBREAK, stop);
#endif
#ifdef SIGUSR1
    std::signal(SIGUSR1, [](int) { reloading=1; });
#endif
    packages::Participant participant(file);
    host.enable_config_edits(!dev);
    host.load(file);
    if (wait_ready) await_startup(host);
    if (watch_native) watch_native();
    Json previous = Json::object();
    auto show = [&] {
        auto rows = host.status().at("rows");
        for (auto& [id,row] : rows.items()) if (!previous.contains(id) || previous.at(id) != row) {
            std::cout << id << ": " << row.at("state").get<std::string>();
            if (!row.at("error").text().empty()) std::cout << ": " << row.at("error").text();
            std::cout << std::endl;
        }
        for (auto& [id,row] : previous.items()) if (!rows.contains(id)) std::cout << id << ": stopped" << std::endl;
        previous = std::move(rows);
    };
    Input input;
    Tickets tickets;
    auto files = watch ? watched(host,file,dev) : Stamps{};
    if (stdio) {
        reply({{"ok",true},{"value",host.status()}});
    } else show();
    auto next_check = std::chrono::steady_clock::now();
    auto stable_at = std::chrono::steady_clock::time_point::max();
    auto retry_delay = 100ms;
    Names refresh;
    while (!stopping) {
        if (participant.offered()) {
            auto before=watched(host,file,true);
            participant.participate(host,file,[&] {
                Names dirty;
                for (auto& [path,info] : before) {
                    // The new configuration can prune a transitive row.
                    // Do not request a refresh for a removed entry.
                    auto current=stamp(path);
                    if (current && current!=info.first)
                        dirty.insert(info.second.begin(),info.second.end());
                }
                return dirty;
            });
            if (watch) files=watched(host,file,dev);
            participant.done();
            continue;
        }
        if (watch_native) {
            host.poll(0ms);
            watch_native();
        } else host.poll(stdio ? 10ms : 100ms);
        std::string line;
        if (stdio && input.take(line)) {
#ifdef RUTIS_PROJECT
            if (!watch_native || !rutis_project_command(line.data(),line.size()))
#endif
                request(host,file,line,tickets);
        }
        if (reloading || (watch && std::chrono::steady_clock::now()>=next_check)) {
            auto now = std::chrono::steady_clock::now();
            next_check = now+100ms;
            for (auto& [p,info] : files) {
                auto updated = stamp(p);
                if (info.first == updated) continue;
                retry_delay=100ms;
                stable_at=now+500ms;
                info.first = updated;
                refresh.insert(info.second.begin(),info.second.end());
            }
            if ((reloading || now>=stable_at) && !stopping) {
                reloading=0;
                stable_at=std::chrono::steady_clock::time_point::max();
                try {
                    auto before=host.status().at("rows");
                    host.load(file,refresh);
                    auto after=host.status().at("rows");
                    size_t changed=0;
                    for (auto& [id,row] : after.items()) if (!before.contains(id) || before.at(id)!=row) ++changed;
                    for (auto& [id,row] : before.items()) if (!after.contains(id)) ++changed;
                    std::cerr << "rutis-host: reloaded " << file.string() << " (" << changed << " rows changed)\n";
                    if (watch) files = watched(host,file,dev);
                } catch (const detail::StateBusy& e) {
                    if (retry_delay==100ms) std::cerr << "rutis-host: reload deferred: " << e.what() << '\n';
                    stable_at=std::chrono::steady_clock::now()+retry_delay;
                    retry_delay=std::min(2000ms,retry_delay*2);
                    continue; // Keep every pending source ID until a successful read.
                } catch (const std::exception& e) { std::cerr << "rutis-host: reload rejected: " << e.what() << "; nothing changed\n"; }
                retry_delay=100ms;
                refresh.clear();
            }
        }
        if (!stdio) show();
    }
    finish(host);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        std::vector<std::string> args;
        Names flags;
        std::string timeout;
        for (int i=1;i<argc;++i) {
            std::string s=argv[i];
            if (s=="--shutdown-timeout" || s.starts_with("--shutdown-timeout=")) {
                if (!flags.insert("--shutdown-timeout").second) throw std::runtime_error("duplicate shutdown timeout");
                if (s=="--shutdown-timeout" && ++i>=argc) throw std::runtime_error("missing shutdown timeout");
                timeout=s=="--shutdown-timeout" ? argv[i] : s.substr(s.find('=')+1);
            } else if (s.starts_with("--")) flags.insert(s);
            else args.push_back(s);
        }
        if (flags.contains("--version")) { std::cout << "rutis-host 0.26.0-experimental (C++, protocol 5)\n"; return 0; }
        if (args.empty() || flags.contains("--help")) { std::cout << usage; return 0; }
        auto mode = args.front();
        bool dev = mode=="dev";
        Names allowed;
        if (mode=="run" || dev) {
            allowed = {"--watch-config","--stdio","--shutdown-timeout","--wait-ready"};
            if (flags.contains("--shutdown-timeout")) set_timeout(timeout);
            else if (auto env=std::getenv("RUTIS_SHUTDOWN_TIMEOUT")) set_timeout(env);
        }
        else if (mode=="check") allowed = {"--strict","--json"};
        std::vector<Plugin> plugins;
#ifdef RUTIS_PROJECT
        if (dev) allowed.insert("--project");
#endif
#ifdef RUTIS_RESIDENT
        std::unique_ptr<resident::SourceWatch> native;
        if (dev && flags.contains("--resident")) {
            allowed.insert("--resident");
            native=std::make_unique<resident::SourceWatch>();
            plugins.push_back(native->plugin());
        }
#endif
        for (auto& flag : flags) if (!allowed.contains(flag)) throw std::runtime_error("unknown option " + flag);
        Host host(std::move(plugins));
        if (mode=="invoke" && args.size()>=3 && args.size()<=4) {
            fs::path config=args.size()==4 ? args[3] : "rutis.json";
            packages::Participant barrier(config,true);
            host.load(config);
            await_startup(host,args[1].substr(0,args[1].rfind('.')));
            auto result = invoke(host,args[1],Json::parse(args[2]));
            host.shutdown();
            std::cout << result.dump(2) << '\n';
            return 0;
        }
        if (args.size()>2) throw std::runtime_error(usage);
        fs::path file = args.size()==2 ? args[1] : (dev ? "." : "rutis.json");
        if (dev && fs::is_directory(file)) file /= fs::exists(file/"rutis.dev.json") ||
            (!fs::exists(file/"rutis.json") && !fs::exists(file/".rutis-upgrade"))
            ? "rutis.dev.json" : "rutis.json";
        if (mode=="check") {
            packages::Participant barrier(file,true);
            return check(host,file,flags.contains("--strict"),flags.contains("--json"));
        }
        std::function<void()> watch_native;
#ifdef RUTIS_PROJECT
        if (flags.contains("--project")) {
            rutis_project_start();
            watch_native=rutis_project_tick;
        }
#endif
#ifdef RUTIS_RESIDENT
        if (native) {
            native->attach(host,file,flags.contains("--stdio"));
            watch_native=[&] { native->poll(host); };
        }
#endif
        if (mode=="run" || dev) {
            try { return run(host,file,dev || flags.contains("--watch-config"),dev,
                             flags.contains("--stdio"),flags.contains("--wait-ready"),watch_native); }
            catch (...) { finish(host); throw; }
        }
        throw std::runtime_error(usage);
    } catch (const RuntimeEnded& e) {
        std::cerr << "rutis-host: " << e.what() << '\n';
        return 3;
    } catch (const std::exception& e) {
        std::cerr << "rutis-host: " << e.what() << '\n';
        return 1;
    }
}
