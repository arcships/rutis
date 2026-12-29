#pragma once
#include <stdexcept>
#include <string>
#include <cstdint>

#ifdef __ftl_windows__
// FTLC's POSIX descriptors are indices. Use native Winsock handles for
// SSL_set_fd. Imports go through FTLC's Win64 calling convention adapters.
namespace rutis::net {
using SOCKET=uint64_t;
using socklen_t=int;
struct sockaddr { unsigned short sa_family; unsigned char data[126]; };
struct addrinfo {
    int ai_flags,ai_family,ai_socktype,ai_protocol;
    size_t ai_addrlen; char* ai_canonname;
    sockaddr* ai_addr; addrinfo* ai_next;
};
struct WSAPOLLFD { SOCKET fd; short events,revents; };
struct WSADATA { unsigned char data[512]; };
constexpr SOCKET INVALID_SOCKET=~SOCKET(0);
constexpr int AF_INET=2,AF_INET6=23,SOCK_STREAM=1,SOL_SOCKET=0xffff,SO_ERROR=0x1007,
    SO_EXCLUSIVEADDRUSE=-5,IPPROTO_TCP=6,TCP_NODELAY=1,WSAEWOULDBLOCK=10035,
    POLLIN=0x300,POLLOUT=0x10;
constexpr unsigned FIONBIO=0x8004667e;
#define RUTIS_WS __attribute__((import_module("ws2_32.dll")))
extern "C" {
int WSAStartup(unsigned short,WSADATA*) RUTIS_WS __attribute__((import_name("WSAStartup")));
int WSAGetLastError() RUTIS_WS __attribute__((import_name("WSAGetLastError")));
int WSAPoll(WSAPOLLFD*,unsigned,int) RUTIS_WS __attribute__((import_name("WSAPoll")));
int native_getaddrinfo(const char*,const char*,const addrinfo*,addrinfo**) RUTIS_WS __attribute__((import_name("getaddrinfo")));
#define getaddrinfo native_getaddrinfo
void native_freeaddrinfo(addrinfo*) RUTIS_WS __attribute__((import_name("freeaddrinfo")));
#define freeaddrinfo native_freeaddrinfo
int closesocket(SOCKET) RUTIS_WS __attribute__((import_name("closesocket")));
SOCKET WSASocketW(int,int,int,void*,unsigned,unsigned) RUTIS_WS __attribute__((import_name("WSASocketW")));
int ioctlsocket(SOCKET,unsigned,unsigned*) RUTIS_WS __attribute__((import_name("ioctlsocket")));
int native_setsockopt(SOCKET,int,int,const char*,int) RUTIS_WS __attribute__((import_name("setsockopt")));
#define setsockopt native_setsockopt
int native_getsockopt(SOCKET,int,int,char*,int*) RUTIS_WS __attribute__((import_name("getsockopt")));
#define getsockopt native_getsockopt
int native_getsockname(SOCKET,sockaddr*,int*) RUTIS_WS __attribute__((import_name("getsockname")));
#define getsockname native_getsockname
int listen_socket(SOCKET,int) RUTIS_WS __attribute__((import_name("listen")));
int native_bind(SOCKET,const sockaddr*,int) RUTIS_WS __attribute__((import_name("bind")));
#define bind native_bind
int native_connect(SOCKET,const sockaddr*,int) RUTIS_WS __attribute__((import_name("connect")));
#define connect native_connect
SOCKET accept_socket(SOCKET,sockaddr*,int*) RUTIS_WS __attribute__((import_name("accept")));
int native_send(SOCKET,const char*,int,int) RUTIS_WS __attribute__((import_name("send")));
#define send native_send
int native_recv(SOCKET,char*,int,int) RUTIS_WS __attribute__((import_name("recv")));
#define recv native_recv
}
#undef RUTIS_WS
}
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace rutis::net {
#if defined(_WIN32) || defined(__ftl_windows__)
using Socket=SOCKET;
using Len=int;
constexpr auto bad=INVALID_SOCKET;
inline void startup() {
    static bool initialized=[] { WSADATA data{}; return WSAStartup(0x202,&data)==0; }();
    if (!initialized) throw std::runtime_error("Winsock unavailable");
}
inline void close_socket(Socket fd) { closesocket(fd); }
inline Socket open_socket(int family) { return WSASocketW(family,SOCK_STREAM,IPPROTO_TCP,nullptr,0,0x81); }
inline void nonblocking(Socket fd) {
#ifdef __ftl_windows__
    unsigned one=1;
#else
    unsigned long one=1;
    if (!SetHandleInformation(reinterpret_cast<HANDLE>(fd),HANDLE_FLAG_INHERIT,0))
        throw std::runtime_error("cannot protect connection");
#endif
    if (ioctlsocket(fd,FIONBIO,&one)) throw std::runtime_error("cannot set nonblocking mode");
}
inline bool again() { return WSAGetLastError()==WSAEWOULDBLOCK; }
inline bool wait(Socket fd,bool write,int ms) {
    WSAPOLLFD p{fd,short(write ? POLLOUT : POLLIN),0};
    if (WSAPoll(&p,1,ms)<0) throw std::runtime_error("socket poll failed");
    return p.revents!=0;
}
#else
using Socket=int;
using Len=socklen_t;
constexpr auto bad=-1;
inline void startup() {}
inline void close_socket(Socket fd) { close(fd); }
inline Socket open_socket(int family) { return socket(family,SOCK_STREAM,IPPROTO_TCP); }
inline void nonblocking(Socket fd) {
    if (fcntl(fd,F_SETFD,FD_CLOEXEC)<0 || fcntl(fd,F_SETFL,O_NONBLOCK)<0)
        throw std::runtime_error("cannot set socket flags");
#ifdef SO_NOSIGPIPE
    int one=1;
    setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof(one));
#endif
}
inline bool again() { return errno==EAGAIN || errno==EINPROGRESS || errno==EINTR; }
inline bool wait(Socket fd,bool write,int ms) {
    pollfd p{fd,short(write ? POLLOUT : POLLIN),0};
    if (poll(&p,1,ms)<0 && errno!=EINTR) throw std::runtime_error("socket poll failed");
    return p.revents!=0;
}
#endif
#ifndef __ftl_windows__
inline Socket accept_socket(Socket s,sockaddr* a,Len* len) {return ::accept(s,a,len);}
inline int listen_socket(Socket s,int backlog) {return ::listen(s,backlog);}
#endif
struct Handle {
    Socket fd=bad;
    Handle()=default;
    Handle(const Handle&)=delete;
    ~Handle() { reset(); }
    void reset(Socket value=bad) { if (fd!=bad) close_socket(fd); fd=value; }
};
} // namespace rutis::net
