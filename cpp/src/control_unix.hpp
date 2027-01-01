#pragma once
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace rutis::control {
inline unsigned pid() {return static_cast<unsigned>(getpid());}
class Stream {
    int fd=-1;
public:
    Stream()=default;
    Stream(const Stream&)=delete;
    Stream& operator=(const Stream&)=delete;
    explicit Stream(int handle):fd(handle) {
        if (fd<0 || fcntl(fd,F_SETFD,FD_CLOEXEC)<0 || fcntl(fd,F_SETFL,O_NONBLOCK)<0) {
            if (fd>=0) close(fd);
            throw std::runtime_error("cannot open local control socket");
        }
#ifdef SO_NOSIGPIPE
        int yes=1;
        setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
#endif
    }
    ~Stream() {if (fd>=0) close(fd);}
    Stream(Stream&& other) noexcept : fd(other.fd) {other.fd=-1;}
    explicit operator bool() const {return fd>=0;}
    int native() const {return fd;}
    static bool pending() {return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR;}
    int read(char* data,size_t size) {
        auto n=recv(fd,data,size,0);
        return n>0?int(n):n<0 && pending()?0:-1;
    }
    int write(const char* data,size_t size) {
        int flags=0;
#ifdef MSG_NOSIGNAL
        flags=MSG_NOSIGNAL;
#endif
        auto n=send(fd,data,size,flags);
        return n<0 && pending()?0:int(n);
    }
};
class Endpoint {
    std::string base_,path_;
    static std::string base(bool create) {
        auto xdg=std::getenv("XDG_RUNTIME_DIR");
        std::string dir=xdg && xdg[0]=='/'?xdg:"/tmp";
        dir+="/rutis-"+std::to_string(geteuid());
        if (create && mkdir(dir.c_str(),0700)<0 && errno!=EEXIST)
            throw std::runtime_error("cannot create user control directory "+dir);
        struct stat info{};
        if (lstat(dir.c_str(),&info)<0) {
            if (!create && errno==ENOENT) return {};
            throw std::runtime_error("cannot inspect control directory "+dir);
        }
        if (!S_ISDIR(info.st_mode) || info.st_uid!=geteuid() || (info.st_mode&0777)!=0700)
            throw std::runtime_error("unsafe control directory (expected owner and mode 0700): "+dir);
        return dir;
    }
    static bool ours(const std::string& path,struct stat& st) {
        return lstat(path.c_str(),&st)==0 && S_ISSOCK(st.st_mode) && st.st_uid==geteuid() && !(st.st_mode&0077);
    }
    // sun_path limits the spelling supplied to bind/connect, not the location
    // of the socket. Keep it in the checked XDG directory, even on Darwin.
    struct Address : sockaddr_un {
        char temp[32]="/tmp/rutis-ctl-XXXXXX";
        std::string alias;
        explicit Address(std::string path) : sockaddr_un{} {
            sun_family=AF_UNIX;
            if (path.size()>=sizeof(sun_path)) {
                auto slash=path.rfind('/');
                auto parent=path.substr(0,slash);
                auto suffix=path.substr(slash);
                if (std::strlen(temp)+2+suffix.size()>=sizeof(sun_path))
                    throw std::runtime_error("local control path too long");
                alias.reserve(sizeof(temp)+2);
                if (!mkdtemp(temp)) throw std::runtime_error("cannot create private control alias");
                alias.assign(temp).append("/d");
                if (symlink(parent.c_str(),alias.c_str())) {
                    rmdir(temp);
                    throw std::runtime_error("cannot shorten local control path");
                }
                std::memcpy(sun_path,alias.c_str(),alias.size());
                std::memcpy(sun_path+alias.size(),suffix.c_str(),suffix.size()+1);
            } else std::memcpy(sun_path,path.c_str(),path.size()+1);
        }
        Address(const Address&)=delete;
        sockaddr* native() {return reinterpret_cast<sockaddr*>(static_cast<sockaddr_un*>(this));}
        ~Address() {
            if (!alias.empty()) {unlink(alias.c_str());rmdir(temp);}
        }
    };
    static bool peer(int fd) {
#ifdef __linux__
        ucred who{};
        socklen_t len=sizeof(who);
        return !getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&who,&len) && who.uid==geteuid();
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
        uid_t uid;
        gid_t group;
        return !getpeereid(fd,&uid,&group) && uid==geteuid();
#else
        return true; // protected by the private directory and socket mode
#endif
    }
    struct stat identity_{};
    Stream socket_;
    void clear() const {
        struct stat now{};
        if (ours(path_,now) && now.st_dev==identity_.st_dev && now.st_ino==identity_.st_ino) unlink(path_.c_str());
    }
public:
    Endpoint(const std::string& key)
        : base_(base(true)), path_(base_+"/"+key+"-"+std::to_string(pid())),
          socket_(::socket(AF_UNIX,SOCK_STREAM,0)) {
        Address a(path_);
        for (auto& [name,number] : find(key)) {
            struct stat old{};
            if (number!=pid() && kill(static_cast<pid_t>(number),0)<0 && errno==ESRCH && ours(name,old))
                unlink(name.c_str());
        }
        struct stat prev{};
        if (ours(path_,prev)) unlink(path_.c_str()); // PID reused after a crash
        if (bind(socket_.native(),a.native(),sizeof(sockaddr_un))<0)
            throw std::runtime_error("local control path already in use: "+path_);
        if (chmod(path_.c_str(),0600)<0 || !ours(path_,identity_) || listen(socket_.native(),64)<0) {
            unlink(path_.c_str());
            throw std::runtime_error("cannot protect local control socket");
        }
    }
    ~Endpoint() {clear();}
    Stream accept_one() {
        int fd=::accept(socket_.native(),nullptr,nullptr);
        if (fd<0) return {};
        Stream client(fd);
        if (!peer(fd)) return {};
        return client;
    }
    static Paths find(const std::string& key) {
        auto root=base(false);
        Paths paths;
        if (!root.empty()) for (auto& entry : std::filesystem::directory_iterator(root)) {
            auto no=endpoint_pid(entry.path().filename().string(),key+"-");
            if (!no) continue;
            struct stat st{};
            auto path=entry.path().string();
            if (ours(path,st)) paths.emplace(path,no);
        }
        return paths;
    }
    static Stream open(const std::string& path,unsigned number) {
        Stream s(::socket(AF_UNIX,SOCK_STREAM,0));
        Address a(path);
        if (connect(s.native(),a.native(),sizeof(sockaddr_un))<0) {
            if (errno==ECONNREFUSED || errno==ENOENT) return {};
            throw std::runtime_error("local control connection refused or busy");
        }
        if (!peer(s.native())) throw std::runtime_error("control user mismatch");
#ifdef __linux__
        ucred who{};
        socklen_t len=sizeof(who);
        if (getsockopt(s.native(),SOL_SOCKET,SO_PEERCRED,&who,&len) || static_cast<unsigned>(who.pid)!=number)
            throw std::runtime_error("control PID mismatch");
#else
        (void)number;
#endif
        return s;
    }
};
}
