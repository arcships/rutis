#include "local.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rutis {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace {
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket invalid = INVALID_SOCKET;
void close_socket(Socket fd) { closesocket(fd); }
struct Winsock {
    Winsock() {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2,2), &data)) throw std::runtime_error("WSAStartup failed");
    }
    ~Winsock() { WSACleanup(); }
};
#else
using Socket = int;
constexpr Socket invalid = -1;
void close_socket(Socket fd) { close(fd); }
#endif

struct Descriptor {
    Socket fd = invalid;
    ~Descriptor() { reset(); }
    void reset() { if (fd != invalid) close_socket(fd); fd = invalid; }
    void private_fd() {
#ifdef _WIN32
        if (!SetHandleInformation(reinterpret_cast<HANDLE>(fd), HANDLE_FLAG_INHERIT, 0))
#else
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
#endif
            throw std::runtime_error("cannot protect local socket");
    }
};
std::string secret() {
    std::array<unsigned char, 32> bytes{};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
#else
    if (!std::ifstream("/dev/urandom", std::ios::binary).read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
#endif
        throw std::runtime_error("cannot create channel token");
    constexpr char alphabet[] = "0123456789abcdef";
    std::string result;
    for (auto b : bytes) { result += alphabet[b >> 4]; result += alphabet[b & 15]; }
    return result;
}
bool wait_readable(const std::vector<Socket>& sockets, Millis timeout) {
    fd_set set;
    FD_ZERO(&set);
    int highest = 0;
    if (sockets.size() > FD_SETSIZE) throw std::runtime_error("too many runtime sessions");
    for (auto fd : sockets) {
#ifndef _WIN32
        if (fd >= FD_SETSIZE) throw std::runtime_error("socket exceeds select limit");
        highest = std::max(highest, fd);
#endif
        FD_SET(fd, &set);
    }
    auto ms = std::max<int64_t>(0, timeout.count());
    timeval tv{static_cast<long>(ms/1000), static_cast<int>((ms%1000)*1000)};
    int n = select(highest+1, &set, nullptr, nullptr, &tv);
#ifndef _WIN32
    if (n < 0 && errno == EINTR) return false;
#endif
    if (n < 0) throw std::runtime_error("runtime socket wait failed");
    return n > 0;
}
class SocketTransport final : public Transport {
public:
    Descriptor socket;
    std::string buffer;
    size_t searched=0,limit=16*1024*1024;
    size_t max_message() const override { return limit; }
    void send_line(const std::string& line) override;
    bool read_line(std::string& line, Millis timeout) override;
    bool ready() const override { return buffer.find('\n',searched) != std::string::npos; }
    intptr_t socket_handle() const override { return static_cast<intptr_t>(socket.fd); }
};
} // namespace

std::string local_image_id() { return secret(); }

LocalConnection given_local(const std::string& address,size_t max_message) {
    auto stream=std::make_unique<SocketTransport>();
    stream->limit=max_message;
    auto number=[&](size_t offset,int min,int max) {
        int result=0;
        auto end=address.data()+address.size();
        auto parsed=std::from_chars(address.data()+offset,end,result);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end || result<min || result>max)
            throw std::runtime_error("invalid test channel");
        return result;
    };
#if !defined(_WIN32) && !defined(__ftl_windows__)
    if (address.starts_with("fd:")) {
        int fd=number(3,3,FD_SETSIZE-1);
        sockaddr_storage peer{};
        socklen_t len=sizeof(peer);
        int kind=0;
        socklen_t klen=sizeof(kind);
        if (getpeername(fd,reinterpret_cast<sockaddr*>(&peer),&len) || peer.ss_family!=AF_UNIX ||
            getsockopt(fd,SOL_SOCKET,SO_TYPE,&kind,&klen) || kind!=SOCK_STREAM)
            throw std::runtime_error("expected a connected local socket for test");
        stream->socket.fd=fd;
        stream->socket.private_fd();
        return {nullptr,std::move(stream)};
    }
#endif
    const std::string prefix="tcp:127.0.0.1:";
    if (!address.starts_with(prefix)) throw std::runtime_error("test channel must be a local socket or tcp:127.0.0.1:<port>");
    int port=number(prefix.size(),1,65535);
    auto env=std::getenv("RUTIS_CHANNEL_TOKEN");
    if (!env || !*env || std::string_view(env).find_first_of("\r\n")!=std::string_view::npos)
        throw std::runtime_error("test channel needs RUTIS_CHANNEL_TOKEN from the SDK test runner");
#ifdef _WIN32
    static Winsock winsock;
#endif
    stream->socket.fd=::socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if (stream->socket.fd==invalid) throw std::runtime_error("cannot create test socket");
    stream->socket.private_fd();
    sockaddr_in dest{};
    dest.sin_family=AF_INET;
    dest.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    dest.sin_port=htons(static_cast<unsigned short>(port));
    if (::connect(stream->socket.fd,reinterpret_cast<sockaddr*>(&dest),sizeof(dest)))
        throw std::runtime_error("cannot connect to SDK test channel");
    int on=1;
    setsockopt(stream->socket.fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&on), sizeof(on));
    stream->send_line(env);
    return {nullptr,std::move(stream)};
}

LocalConnection start_local(const RuntimeCommand& command,Clock::time_point deadline,
                            const std::atomic_bool& stopping,size_t max_message) {
#ifdef _WIN32
    static Winsock winsock;
#endif
    Descriptor listener{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    if (listener.fd == invalid) throw std::runtime_error("cannot create local socket");
    listener.private_fd();
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    if (::bind(listener.fd, reinterpret_cast<sockaddr*>(&addr), len) || listen(listener.fd, 4) ||
        getsockname(listener.fd, reinterpret_cast<sockaddr*>(&addr), &len))
        throw std::runtime_error("cannot listen on loopback");
    const auto token = secret();
    auto child = std::make_unique<ChildProcess>(command, "tcp:127.0.0.1:" + std::to_string(ntohs(addr.sin_port)), token,
                                                command.replaceable_image ? secret() : std::string{});
    // A failed handshake must not spend another full shutdown grace period
    // waiting for a child which never mounted.
    child->stop_by(deadline);
    auto stream = std::make_unique<SocketTransport>();
    stream->limit=max_message;
    while (Clock::now() < deadline) {
        if (stopping.load()) throw std::runtime_error(command.endpoint+" startup cancelled");
        if (child->exited()) throw std::runtime_error(command.endpoint + " exited before connecting");
        auto left=std::chrono::duration_cast<Millis>(deadline-Clock::now());
        if (!wait_readable({listener.fd},std::min(left,50ms))) continue;
        stream->socket.fd = accept(listener.fd, nullptr, nullptr);
        if (stream->socket.fd == invalid) throw std::runtime_error("accept failed");
        stream->socket.private_fd();
        int on = 1;
        setsockopt(stream->socket.fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&on), sizeof(on));
#ifdef _WIN32
        DWORD timeout = 5000;
#else
        timeval timeout{5,0};
#endif
        setsockopt(stream->socket.fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout));
#ifdef SO_NOSIGPIPE
        setsockopt(stream->socket.fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        std::string presented;
        auto auth=std::min(deadline,Clock::now()+2s);
        while (!stopping.load() && Clock::now()<auth) {
            if (stream->read_line(presented, std::min(std::chrono::duration_cast<Millis>(auth-Clock::now()),50ms))) {
                if (presented==token) return {std::move(child),std::move(stream)};
                break;
            }
        }
        stream->socket.reset();
        stream->buffer.clear();
        stream->searched=0;
    }
    throw std::runtime_error(command.endpoint + " greeting timed out before authenticating");
}


void SocketTransport::send_line(const std::string& line) {
    if (line.size() > limit) throw std::runtime_error("frame exceeds local max_message");
    std::string packet = line + '\n';
    size_t offset = 0;
    while (offset < packet.size()) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        auto sent = send(socket.fd, packet.data()+offset, static_cast<int>(packet.size()-offset), flags);
        if (sent <= 0) throw std::runtime_error("runtime write failed");
        offset += sent;
    }
}
bool SocketTransport::read_line(std::string& line, Millis timeout) {
    auto deadline = Clock::now() + timeout;
    while (true) {
        auto end = buffer.find('\n',searched);
        if (end != std::string::npos && end <= limit) {
            line = buffer.substr(0, end);
            buffer.erase(0, end+1);
            searched=0;
            return true;
        }
        searched=buffer.size();
        if (buffer.size() > limit) throw std::runtime_error("frame exceeds local max_message");
        if (!wait_readable({socket.fd}, timeout)) return false;
        char bytes[16384];
        auto n = recv(socket.fd, bytes, sizeof(bytes), 0);
        if (n <= 0) throw std::runtime_error("runtime disconnected");
        buffer.append(bytes, n);
        timeout = std::chrono::duration_cast<Millis>(deadline-Clock::now());
        if (timeout.count() < 0 && !ready()) return false;
    }
}

void wait_transports(const std::vector<Transport*>& channels, Millis timeout) {
    std::vector<Socket> fds;
    for (auto c : channels) {
        if (c->ready()) return;
        auto handle = c->socket_handle();
        if (handle != -1) fds.push_back(static_cast<Socket>(handle));
    }
    if (fds.empty()) std::this_thread::sleep_for(timeout);
    else wait_readable(fds, timeout);
}
} // namespace rutis
