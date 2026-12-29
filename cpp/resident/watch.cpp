#include "watch.hpp"
#include "../src/paths.hpp"
#include <iostream>
#include <thread>

namespace rutis::resident {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

// FTLC's Windows target exposes a POSIX runtime. Use the Windows directory
// notification API directly so an idle host can sleep until a save or rename.
#define KERNEL(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
KERNEL(MultiByteToWideChar) int wide(unsigned,unsigned,const char*,int,unsigned short*,int);
KERNEL(FindFirstChangeNotificationW) void* changes(const unsigned short*,int,unsigned);
KERNEL(FindNextChangeNotification) int rearm(void*);
KERNEL(FindCloseChangeNotification) int close_watch(void*);
KERNEL(WaitForSingleObject) unsigned wait_for(void*,unsigned);
KERNEL(CreateFileW) void* open_file(const unsigned short*,unsigned,unsigned,void*,unsigned,unsigned,void*);
KERNEL(ReadFile) int read_file(void*,void*,unsigned,unsigned*,void*);
KERNEL(CloseHandle) int close_file(void*);
KERNEL(GetLastError) unsigned last_error();
#undef KERNEL

std::vector<unsigned short> wide_path(const fs::path& file) {
    auto path=detail::utf8(file);
    for (auto& ch:path) if (ch=='/') ch='\\';
    std::vector<unsigned short> buffer(path.size()+1);
    if (!wide(65001,8,path.c_str(),-1,buffer.data(),int(buffer.size())))
        throw std::runtime_error("invalid source directory path");
    return buffer;
}

void* open_watch(const fs::path& directory) {
    auto buffer=wide_path(directory);
    // FILE_NOTIFY_CHANGE_FILE_NAME | SIZE | LAST_WRITE
    auto handle=changes(buffer.data(),0,1|8|16);
    if (!handle || handle==reinterpret_cast<void*>(-1))
        throw std::runtime_error("cannot watch "+detail::utf8(directory));
    return handle;
}

std::string read_source(const fs::path& path,bool& present) {
    // Read a bounded snapshot from one handle. Share read, write and delete
    // with editors and close immediately, before compilation or any logging.
    auto name=wide_path(path);
    auto handle=open_file(name.data(),0x80000000u,7,nullptr,3,0x80,nullptr);
    if (handle==reinterpret_cast<void*>(-1)) {
        if (last_error()==2 && !present) return {};
        throw std::runtime_error("file unavailable");
    }
    present=true;
    char data[65537];
    unsigned size=0;
    auto ok=read_file(handle,data,sizeof data,&size,nullptr);
    close_file(handle);
    if (!ok) throw std::runtime_error("incomplete read");
    if (!size || size==sizeof data) throw std::runtime_error("expected 1..65536 bytes");
    std::string text(data,size);
    if (text.find('\0')!=text.npos) throw std::runtime_error("unexpected NUL");
    return text;
}

std::string verify_service(Host& host, const Slot& slot) {
    // Functional expectations belong in the source's static_assert tests.
    // Check the actual service binding here without advancing the plugin.
    auto probe=[&](int x) {
        int value=host.call("rutis/compute","eval",Json::array({x})).get<int>();
        if (value!=slot.data->active->eval(x,slot.data->state.load()))
            throw std::runtime_error("eval did not dispatch to the new function");
        return std::to_string(value);
    };
    return "eval(3)="+probe(3)+" eval(-2)="+probe(-2);
}

std::string verify_message(Host& host,const Transform& fn) {
    if (host.status().at("services").contains("absent"))
        throw std::runtime_error("service absent already exists");
    auto expected="service absent"+fn.suffix();
    try {
        host.call("absent","get");
    } catch (const std::runtime_error& e) {
        if (expected==e.what()) return "absent.get verified";
    }
    throw std::runtime_error("absent.get diagnostic mismatch");
}
} // namespace

SourceWatch::~SourceWatch() {
    if (notification) close_watch(notification);
}

void SourceWatch::attach(Host& host,const fs::path& config,bool has_controller) {
    directory=detail::full_path(config).parent_path();
    stdio=has_controller;
    notification=open_watch(directory);
    host.set_unavailable_suffix([this](const char* fallback) {
        return diagnostic ? diagnostic->suffix() : std::string(fallback);
    });
}

void SourceWatch::update(Host& host,File& file) {
    const auto path=directory/file.name;
    const bool is_message=(&file==&message);
    // Retry missing or partially written files, but do not repeatedly compile
    // a rejected version during periodic rescans.
    auto read=[&] {
        try { return read_source(path,file.present); }
        catch (...) { file.seen.clear(); throw; }
    };
    try {
        auto source=read();
        if (source==file.seen) return;
        file.seen=source;
        file.error.clear();
        std::shared_ptr<Transform> other=compiler.compile(source,is_message);
        auto exchange=[&] {
            if (is_message) diagnostic.swap(other);
            else slot.swap(other);
        };
        exchange();
        std::string result;
        try {
            result=is_message ? verify_message(host,*diagnostic) : verify_service(host,slot);
            if (read()!=source) {
                exchange();
                file.seen.clear();
                retry=true;
                return;
            }
        } catch (...) {
            exchange();
            throw;
        }
        other.reset();
        ++revision;
        (stdio ? std::cerr : std::cout) << "reloaded " << file.name << " #" << revision
            << " " << result << std::endl;
    } catch (const std::exception& error) {
        if (file.error!=error.what()) {
            file.error=error.what();
            std::cerr << "rejected " << file.name << " (running #" << revision
                      << ") " << file.error << std::endl;
        }
    }
}

void SourceWatch::poll(Host& host) {
    if (!first && !retry) {
        auto state=wait_for(notification,10);
        if (state==0) {
            // Leave a quiet interval before opening the destination of a rename.
            // Rescan once a second even on a continuously busy directory.
            if (!rearm(notification)) throw std::runtime_error("cannot resume source watch");
            std::this_thread::sleep_for(650us);
            // If another write arrived, leave the notification signalled and
            // pump the host before waiting for the next quiet interval.
            if (wait_for(notification,0)==0 && Clock::now()<rescan) return;
        } else if (state!=258) throw std::runtime_error("source watch failed");
        else if (Clock::now()<rescan) return;
    }
    retry=false;
    rescan=Clock::now()+1s;
    update(host,compute);
    update(host,message);
    first=false;
}
} // namespace rutis::resident
