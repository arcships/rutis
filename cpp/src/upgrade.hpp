#pragma once
// CLI-only package coordination. The embedding API and Core know nothing
// about package layout or the filesystem protocol in rutis_dev/upgrade.py.
#include <rutis/host.hpp>
#include "paths.hpp"
#include "reload.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#ifdef __ftl_windows__
extern "C" {
int __k32_MultiByteToWideChar(unsigned,unsigned,const char*,int,unsigned short*,int);
int __k32_CloseHandle(void*);
unsigned __k32_GetLastError();
void* lease_open(const unsigned short*,unsigned,unsigned,void*,unsigned,unsigned,void*)
    __attribute__((import_module("kernel32.dll"),import_name("CreateFileW")));
int lease_lock(void*,unsigned,unsigned,unsigned,unsigned)
    __attribute__((import_module("kernel32.dll"),import_name("LockFile")));
}
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace rutis::packages {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Same lock as Python's msvcrt.locking / flock, automatically released on
// process death. Child runtimes must never inherit the lease.
class Lease {
#if defined(_WIN32) || defined(__ftl_windows__)
    void* handle=nullptr;
#else
    int fd=-1;
#endif
public:
    Lease()=default;
    Lease(const Lease&)=delete;
    Lease& operator=(const Lease&)=delete;
    ~Lease() { close(); }
    void close() {
#ifdef __ftl_windows__
        if (handle) __k32_CloseHandle(handle);
        handle=nullptr;
#elif defined(_WIN32)
        if (handle) CloseHandle(handle);
        handle=nullptr;
#else
        if (fd>=0) ::close(fd);
        fd=-1;
#endif
    }
    bool acquire(const fs::path& file) {
#if defined(_WIN32) || defined(__ftl_windows__)
#ifdef __ftl_windows__
        auto text=detail::utf8(file);
        std::u16string wide(text.size()+1,u'\0');
        if (!__k32_MultiByteToWideChar(65001,8,text.data(),static_cast<int>(text.size()),
                reinterpret_cast<unsigned short*>(wide.data()),static_cast<int>(text.size())))
            throw std::runtime_error("invalid lease path");
        handle=lease_open(reinterpret_cast<const unsigned short*>(wide.c_str()),0xc0000000,7,nullptr,4,128,nullptr);
        if (handle!=reinterpret_cast<void*>(-1) && lease_lock(handle,0,0,1,0)) return true;
        auto error=__k32_GetLastError();
#else
        handle=CreateFileW(file.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                           nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (handle!=INVALID_HANDLE_VALUE && LockFile(handle,0,0,1,0)) return true;
        auto error=GetLastError();
#endif
        if (handle==reinterpret_cast<void*>(-1)) handle=nullptr;
        close();
        if (error==33) return false; // ERROR_LOCK_VIOLATION
#else
        fd=::open(file.c_str(),O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
        if (fd>=0) {
            if (::flock(fd,LOCK_EX|LOCK_NB)==0) return true;
            auto error=errno;
            close();
            if (error==EWOULDBLOCK) return false;
        }
#endif
        throw std::runtime_error("cannot lock project file: "+detail::utf8(file));
    }
};

class Participant {
    fs::path root, journal, lease, vote;
    Lease registration;

    static void mark(const fs::path& file, const std::string& data={}) {
        std::ofstream out(file);
        out << data;
        out.close();
        if (!out) throw std::runtime_error("cannot acknowledge package upgrade");
    }
    bool committed() const { return !fs::exists(journal/"new"/"rutis.lock"); }

    // Writer died. Repeat the same fixed-name, non-destructive undo as the
    // installer. Leave garbage collection to the next SDK command, after
    // every surviving participant has observed the decision.
    void recover() {
        if (!fs::exists(journal)) return;
        if (fs::is_symlink(journal) || !fs::is_regular_file(journal/"v1") ||
            !fs::is_directory(journal/"new") || !fs::is_directory(journal/"old") ||
            fs::is_symlink(journal/"new") || fs::is_symlink(journal/"old"))
            throw std::runtime_error("invalid package journal, backups preserved");
        if (committed() || fs::exists(journal/"restored")) return;
        mark(journal/"abort");
        for (auto name : {"rutis.json","rutis.package.json",".rutis"}) {
            auto saved=journal/"old"/name, staged=journal/"new"/name, live=root/name;
            if (!fs::exists(saved)) continue;
            if (fs::is_symlink(saved) || fs::is_symlink(live) || (fs::exists(live) && fs::exists(staged)))
                throw std::runtime_error("unsafe package recovery, backups preserved");
            if (fs::exists(live)) fs::rename(live,staged);
            fs::rename(saved,live);
        }
        mark(journal/"restored");
    }
    void tick() {
        std::this_thread::sleep_for(10ms);
        Lease writer;
        if (writer.acquire(root/".rutis-edit")) {
            try { recover(); }
            catch (const fs::filesystem_error&) {
                // A sharing violation can outlive the installer. Keep the
                // old generation parked and retry rather than exiting.
                std::this_thread::sleep_for(100ms);
            }
        }
    }
    void require_trial() {
        if (fs::exists(journal/"abort")) throw std::runtime_error("package upgrade cancelled");
    }
public:
    explicit Participant(const fs::path& file, bool transient=false) {
        root=detail::full_path(file).parent_path();
        journal=root/".rutis-upgrade";
        // A development override (rutis.dev.json) shares the installation
        // with rutis.json. Enrol by application directory, not config name.
        if (!fs::exists(root/"rutis.package.json") && !fs::exists(journal)) return;
        // For short SDK calls the parent already holds the edit lock.
        // Direct invocations must repair an interrupted swap before loading.
        if (transient && !fs::exists(journal)) return;
        Lease writer;
        if (!writer.acquire(root/".rutis-edit")) throw std::runtime_error("project edit in progress, retry startup");
        recover();
        if (transient) return;
        auto hosts=root/".rutis-stage-hosts";
        if (fs::is_symlink(hosts)) throw std::runtime_error("invalid host directory");
        fs::create_directories(hosts);
        std::random_device random;
        std::string id;
        for (int i=0;i<16;++i) id+="0123456789abcdef"[random()&15];
        lease=hosts/id;
        if (!registration.acquire(lease)) throw std::runtime_error("duplicate package host lease");
        vote=journal/"votes"/id;
    }
    ~Participant() {
        registration.close();
        std::error_code ignored;
        if (!lease.empty()) fs::remove(lease,ignored);
    }
    bool offered() const {
        return !vote.empty() && fs::is_directory(vote) && !fs::exists(vote/"done");
    }
    void participate(Host& host, const fs::path& file, const std::function<Names()>& changed) {
        try {
            mark(vote/"paused");
            while (!fs::exists(journal/"trial")) { require_trial(); tick(); }
            require_trial();
            auto refresh=changed();
            bool deferred=false;
            for (;;) {
                require_trial();
                try {
                    host.load_transactional(file,refresh,[&] {
                        mark(vote/"ready");
                        while (!committed()) { require_trial(); tick(); }
                    });
                    break;
                } catch (const detail::StateBusy& e) {
                    if (!deferred) std::cerr << "rutis-host: reload deferred: " << e.what() << '\n';
                    deferred=true;
                    host.poll(10ms);
                    tick();
                }
            }
            std::cerr << "rutis-host: reloaded " << file.string() << " (package upgrade)\n";
        } catch (const std::exception& e) {
            auto tmp=vote/"reason";
            mark(tmp,e.what());
            fs::rename(tmp,vote/"error");
            std::cerr << "rutis-host: reload rejected: " << e.what() << "; previous generation retained\n";
            while (!fs::exists(journal/"restored") && !committed()) tick();
        }
    }
    void done() { mark(vote/"done"); }
};
} // namespace rutis::packages
