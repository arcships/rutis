#pragma once

// Unix npm entry point. The launcher and the host can both receive a single
// group TERM. Two separate signals to their PIDs must still count as two.
#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

namespace rutis::detail {
class LauncherTerms {
    static_assert(std::atomic_uint::is_always_lock_free);
    static inline std::atomic_uint delivered{};
    int channel=-1, gate=-1;
    pid_t marker=-1;
    unsigned direct=0, targeted=0, forwarded=0;
    bool group=false, skip_forward=false;

    static void release(int& fd) noexcept {
        if (fd>=0) ::close(fd);
        fd=-1;
    }
    static void receive(int) noexcept { delivered.fetch_add(1,std::memory_order_relaxed); }

    // Only a signal to the process group reaches this child. It keeps no
    // project, application or terminal descriptors. Closing the sole writer
    // lets it exit on an individual TERM or an ordinary host shutdown.
    void start_marker() {
        int pipefd[2];
        if (::pipe(pipefd)) throw std::runtime_error("cannot create launcher signal pipe");
        gate=pipefd[1];
        if (::fcntl(gate,F_SETFD,FD_CLOEXEC)<0) {
            ::close(pipefd[0]);
            throw std::runtime_error("cannot isolate launcher signal pipe");
        }
        long limit=::sysconf(_SC_OPEN_MAX);
        if (limit<0) limit=65536;
        sigset_t blocked,old;
        // Darwin's signal.h provides these set operations as macros.
        sigemptyset(&blocked);
        for (int sig : {SIGTERM,SIGUSR1,SIGINT,SIGHUP}) sigaddset(&blocked,sig);
        if (::sigprocmask(SIG_BLOCK,&blocked,&old)) {
            ::close(pipefd[0]);
            throw std::runtime_error("cannot block launcher signals");
        }
        marker=::fork();
        if (!marker) {
            // Fork only during CLI startup before constructing the Host.
            if (::dup2(pipefd[0],0)<0) ::_exit(126);
#if defined(__linux__) && defined(SYS_close_range)
            if (::syscall(SYS_close_range,1u,~0u,0u)<0)
#endif
                for (long fd=1;fd<limit;++fd) ::close(static_cast<int>(fd));
            ::signal(SIGUSR1,SIG_IGN);
            ::signal(SIGINT,SIG_IGN);
            ::signal(SIGHUP,SIG_IGN);
            ::signal(SIGTERM,SIG_DFL);
            sigdelset(&old,SIGTERM);
            ::sigprocmask(SIG_SETMASK,&old,nullptr);
            char unused;
            while (::read(0,&unused,1)<0 && errno==EINTR) {}
            ::_exit(0);
        }
        ::close(pipefd[0]);
        auto handler=::signal(SIGTERM,receive);
        if (::sigprocmask(SIG_SETMASK,&old,nullptr) || marker<0 || handler==SIG_ERR)
            throw std::runtime_error("cannot start launcher signal listener");
    }
public:
    LauncherTerms()=default;
    LauncherTerms(const LauncherTerms&)=delete;
    LauncherTerms& operator=(const LauncherTerms&)=delete;
    ~LauncherTerms() {
        release(channel);
        release(gate);
        if (marker>0) {
            while (::waitpid(marker,nullptr,0)<0 && errno==EINTR) {}
        }
    }
    void install() {
        auto value=std::getenv("RUTIS_LAUNCHER_TERM_FD");
        if (!value) return;
        int fd=-1;
        auto end=value+std::strlen(value);
        auto parsed=std::from_chars(value,end,fd);
        bool valid=parsed.ec==std::errc{} && parsed.ptr==end && fd>=3;
        ::unsetenv("RUTIS_LAUNCHER_TERM_FD");
        sockaddr_storage address{};
        socklen_t size=sizeof(address);
        int type=0;
        socklen_t n=sizeof(type);
        if (!valid || ::fcntl(fd,F_GETFD)!=0 || ::getpeername(fd,reinterpret_cast<sockaddr*>(&address),&size)
            || address.ss_family!=AF_UNIX || ::getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&n)
            || type!=SOCK_STREAM || ::fcntl(fd,F_SETFD,FD_CLOEXEC)<0)
            throw std::runtime_error("invalid launcher descriptor");
        channel=fd;
        start_marker();
    }

    // Only the shutdown monitor consumes the socket and updates this state.
    unsigned poll() noexcept {
        direct+=delivered.exchange(0,std::memory_order_relaxed);
        if (channel>=0) {
            char messages[64];
            auto n=::recv(channel,messages,sizeof(messages),MSG_DONTWAIT);
            if (!n || (n<0 && errno!=EINTR && errno!=EAGAIN && errno!=EWOULDBLOCK)) release(channel);
            for (int i=0;i<n;++i) {
                if (messages[i]=='T') ++targeted;
                else if (messages[i]=='F') ++forwarded;
                else { release(channel); break; }
            }
        }
        if (skip_forward && forwarded) { --forwarded; skip_forward=false; }
        if (!direct && !targeted && !forwarded) return 0;
        if (marker>0) {
            release(gate);
            int status=0;
            auto pid=::waitpid(marker,&status,WNOHANG);
            if (!pid || (pid<0 && errno==EINTR)) return 0;
            marker=-1;
            group=pid>0 && WIFSIGNALED(status) && WTERMSIG(status)==SIGTERM;
        }
        if (group) {
            if (!direct) return 0;
            // The npm forwarder may move out of this group. Only its F
            // notification can duplicate our signal. A T remains distinct.
            if (channel>=0 && ::getpgid(::getppid())==::getpgrp()) {
                if (targeted) --targeted;
                else if (forwarded) --forwarded;
                else return 0;
            } else if (forwarded) --forwarded;
            else skip_forward=true;
            group=false;
        }
        unsigned total=direct+targeted+forwarded;
        direct=targeted=forwarded=0;
        return total;
    }
};
} // namespace rutis::detail
