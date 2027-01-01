#include "network.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include "net_tls.hpp"
#include "net_platform.hpp"

namespace rutis::net {
namespace {
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
using Error=std::runtime_error;
constexpr size_t limit=16*1024*1024;
struct Address {
    bool tls;
    std::string authority,host,port,path;
    Address(std::string url,bool server,bool secure=false) : tls(secure) {
        if (url.empty() || url.find('?')!=url.npos || url.find_first_of("@#\\")!=url.npos ||
            std::any_of(url.begin(),url.end(),[](unsigned char c){return c<=32 || c>=127;}))
            throw Error("invalid remote address");
        if (!server) {
            tls=url.starts_with("wss://");
            if (!tls && !url.starts_with("ws://")) throw Error("expected ws:// or wss://");
            url.erase(0,tls ? 6 : 5);
        }
        auto slash=url.find('/');
        if (server && slash!=url.npos) throw Error("listener needs host:port");
        authority=url.substr(0,slash);
        path=slash==url.npos ? "/" : url.substr(slash);
        auto bracket=authority.find(']');
        auto sep=authority.find(':',bracket==url.npos ? 0 : bracket+1);
        host=authority.substr(0,sep);
        if (host.starts_with("[") && host.ends_with("]")) host=host.substr(1,host.size()-2);
        if (host.empty() || host.find_first_of("?[]%")!=host.npos) throw Error("invalid remote host");
        port=sep==url.npos ? (server ? "" : tls ? "443" : "80") : authority.substr(sep+1);
        unsigned n=0;
        auto end=port.data()+port.size();
        auto p=std::from_chars(port.data(),end,n);
        if (p.ptr!=end || p.ec!=std::errc{} || n>65535 || (!server && !n)) throw Error("invalid remote port");
        // Do not trust a name that could be re-resolved to an external address.
        if (!tls && host=="localhost") host="127.0.0.1";
        if (!tls && host!="127.0.0.1" && host!="::1")
            throw Error("non-loopback connections require TLS (wss://)");
    }
};
struct Addresses {
    addrinfo* first=nullptr;
    explicit Addresses(const Address& a) {
        startup();
        addrinfo hints{};
        hints.ai_socktype=SOCK_STREAM;
        if (getaddrinfo(a.host.c_str(),a.port.c_str(),&hints,&first))
            throw Error("address resolution failed");
    }
    ~Addresses() { if (first) freeaddrinfo(first); }
};
std::shared_ptr<SSL_CTX> context(const std::string& cert,const std::string& key) {
    std::shared_ptr<SSL_CTX> c(SSL_CTX_new(TLS_method()),[](SSL_CTX* p){ if (p) SSL_CTX_free(p); });
    if (!c || SSL_CTX_ctrl(c.get(),SSL_CTRL_SET_MIN_PROTO_VERSION,TLS1_2_VERSION,nullptr)!=1)
        throw Error("TLS initialization failed");
    if (!cert.empty()) {
        if (SSL_CTX_use_certificate_chain_file(c.get(),cert.c_str())!=1 ||
            SSL_CTX_use_PrivateKey_file(c.get(),key.c_str(),SSL_FILETYPE_PEM)!=1 ||
            SSL_CTX_check_private_key(c.get())!=1) throw Error("invalid listener certificate or key");
    } else {
        SSL_CTX_set_verify(c.get(),SSL_VERIFY_PEER,nullptr);
        auto ca=std::getenv("RUTIS_CA");
        auto defaults=SSL_CTX_set_default_verify_paths(c.get());
        if (ca ? SSL_CTX_load_verify_locations(c.get(),ca,nullptr)!=1 : defaults!=1)
            throw Error("auth-rejected: cannot load CA roots");
    }
    return c;
}
std::string random_bytes(int n) {
    std::string bytes(n,'\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()),n)!=1) throw Error("randomness unavailable");
    return bytes;
}
std::string b64(const unsigned char* bytes,int size) {
    unsigned char encoded[32];
    auto n=EVP_EncodeBlock(encoded,bytes,size);
    return {reinterpret_cast<char*>(encoded),size_t(n)};
}
std::string proof(const std::string& key) {
    unsigned char digest[20];
    auto value=key+"258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    if (!SHA1(reinterpret_cast<const unsigned char*>(value.data()),value.size(),digest))
        throw Error("websocket handshake failed");
    return b64(digest,20);
}
std::string lower(std::string text) {
    for (char& c : text) if (c>='A' && c<='Z') c+='a'-'A';
    return text;
}
std::string trim(const std::string& s) {
    auto i=s.find_first_not_of(" \t");
    return i==s.npos ? "" : s.substr(i,s.find_last_not_of(" \t")-i+1);
}
bool contains(const std::string& list,const std::string& token) {
    for (size_t i=0;i<list.size();) {
        auto end=list.find(',',i);
        if (trim(list.substr(i,end-i))==token) return true;
        if (end==list.npos) break;
        i=end+1;
    }
    return false;
}
struct Wire final : Transport {
    Handle sock;
    SSL* ssl=nullptr;
    bool client=false,fragment=false;
    std::string buffer,parts;
    Clock::time_point last=Clock::now(),ping=last,deadline=last+5s;
    Millis interval{10000},timeout{30000};
    std::atomic_bool* cancelled=nullptr;
    Wire() {
        if (auto env=std::getenv("RUTIS_HEARTBEAT")) {
            std::string spec=env;
            auto comma=spec.find(',');
            auto end=spec.data()+spec.size();
            int a=0,b=0;
            if (comma==spec.npos ||
                std::from_chars(spec.data(),spec.data()+comma,a).ptr!=spec.data()+comma ||
                std::from_chars(spec.data()+comma+1,end,b).ptr!=end || a<=0 || b<=a)
                throw Error("RUTIS_HEARTBEAT needs positive ping,timeout milliseconds with ping < timeout");
            interval=Millis(a);
            timeout=Millis(b);
        }
    }
    ~Wire() override { if (ssl) SSL_free(ssl); }
    void check() {
        if ((cancelled && cancelled->load()) || Clock::now()>=deadline)
            throw Error("connection timed out");
    }
    void open(const Address& a) {
        client=true;
        Addresses all(a);
        for (auto ai=all.first;ai;ai=ai->ai_next) {
            check();
            sock.reset(open_socket(ai->ai_family));
            if (sock.fd==bad) continue;
            nonblocking(sock.fd);
            if (!connect(sock.fd,ai->ai_addr,Len(ai->ai_addrlen))) return;
            if (!again()) continue;
            while (!wait(sock.fd,true,25)) check();
            int status=0;
            Len len=sizeof(status);
            if (!getsockopt(sock.fd,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&status),&len) && !status) return;
        }
        throw Error("connection refused");
    }
    bool retry(int n,bool& write) {
        if (!ssl) return n<0 && again();
        auto why=SSL_get_error(ssl,n);
        write=why==SSL_ERROR_WANT_WRITE;
        return write || why==SSL_ERROR_WANT_READ;
    }
    void secure(SSL_CTX* ctx,const std::string& host) {
        auto one=1;
        setsockopt(sock.fd,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&one),sizeof(one));
        if (!ctx) return;
        ssl=SSL_new(ctx);
        if (!ssl || SSL_set_fd(ssl,int(sock.fd))!=1) throw Error("TLS socket unavailable");
        if (client) {
            if (host.find(':')!=host.npos || host.find_first_not_of("0123456789.")==host.npos) {
                if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl),host.c_str())!=1)
                    throw Error("invalid TLS address");
            } else if (SSL_ctrl(ssl,SSL_CTRL_SET_TLSEXT_HOSTNAME,TLSEXT_NAMETYPE_host_name,
                                const_cast<char*>(host.c_str()))!=1 || X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl),host.c_str(),0)!=1)
                throw Error("invalid TLS hostname");
        }
        for (;;) {
            check();
            ERR_clear_error();
            auto n=client ? SSL_connect(ssl) : SSL_accept(ssl);
            if (n==1) break;
            bool write=false;
            if (!retry(n,write)) {
                if (client && SSL_get_verify_result(ssl)!=0) throw Error("auth-rejected: untrusted certificate");
                throw Error("TLS handshake failed");
            }
            wait(sock.fd,write,25);
        }
    }
    void write_all(const std::string& s) {
        auto until=Clock::now()+5s;
        size_t offset=0;
        while (offset<s.size()) {
            if (cancelled) check();
            if (Clock::now()>=until) throw Error("remote write timeout");
            auto ptr=s.data()+offset;
            auto count=int(s.size()-offset);
#if defined(MSG_NOSIGNAL) && !defined(__ftl_windows__)
            constexpr int flags=MSG_NOSIGNAL;
#else
            constexpr int flags=0;
#endif
            if (ssl) ERR_clear_error();
            int n=ssl ? SSL_write(ssl,ptr,count) : send(sock.fd,ptr,count,flags);
            if (n>0) { offset+=n; continue; }
            bool write=true;
            if (!retry(n,write)) throw Error("remote write failed");
            wait(sock.fd,write,25);
        }
    }
    bool more() {
        char block[16384];
        if (ssl) ERR_clear_error();
        int n=ssl ? SSL_read(ssl,block,sizeof(block)) : recv(sock.fd,block,sizeof(block),0);
        if (n>0) { buffer.append(block,n); return true; }
        bool write=false;
        if (!retry(n,write)) throw Error("connection lost");
        return false;
    }
    std::string upgrade(const Address& a,const Routes& routes,const std::string& bearer) {
        std::string key;
        if (client) {
            key=b64(reinterpret_cast<const unsigned char*>(random_bytes(16).data()),16);
            if (bearer.find_first_of("\r\n")!=bearer.npos) throw Error("invalid bearer");
            write_all("GET "+a.path+" HTTP/1.1\r\nHost: "+a.authority+
                "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: "+key+
                "\r\nSec-WebSocket-Protocol: rutis.5\r\n"+(bearer.empty() ? "" : "Authorization: Bearer "+bearer+"\r\n")+"\r\n");
        }
        size_t end;
        while ((end=buffer.find("\r\n\r\n"))==buffer.npos) {
            check();
            if (buffer.size()>16384) throw Error("upgrade header too large");
            if (!more()) wait(sock.fd,false,25);
        }
        if (end>16384) throw Error("upgrade header too large");
        auto header=buffer.substr(0,end+2);
        buffer.erase(0,end+4);
        auto first=header.find("\r\n");
        auto start=header.substr(0,first);
        std::map<std::string,std::string> fields;
        for (auto i=first+2;i<header.size();) {
            auto j=header.find("\r\n",i),sep=header.find(':',i);
            if (sep>=j || sep==i || !fields.emplace(lower(header.substr(i,sep-i)),trim(header.substr(sep+1,j-sep-1))).second)
                throw Error("malformed upgrade headers");
            i=j+2;
        }
        if (client && !start.starts_with("HTTP/1.1 101 ")) {
            if (start.starts_with("HTTP/1.1 403") || start.starts_with("HTTP/1.1 401")) throw Error("auth-rejected: upgrade refused");
            if (start.starts_with("HTTP/1.1 426") || start.starts_with("HTTP/1.1 400")) throw Error("incompatible: upgrade refused, local protocol 5, upgrade the other endpoint");
            throw Error("upgrade failed");
        }
        if (!contains(lower(fields["connection"]),"upgrade") || lower(fields["upgrade"])!="websocket")
            throw Error("invalid WebSocket upgrade");
        auto protocol=fields["sec-websocket-protocol"];
        if (client) {
            if (protocol!="rutis.5" || fields["sec-websocket-accept"]!=proof(key) || fields.contains("sec-websocket-extensions"))
                throw Error("incompatible: WebSocket negotiation failed");
            return {};
        }
        auto& auth=fields["authorization"];
        std::string row;
        if (auth.starts_with("Bearer ")) for (auto& [name,token] : routes)
            if (!token.empty() && token.size()==auth.size()-7 && !CRYPTO_memcmp(token.data(),auth.data()+7,token.size())) row=name;
        if (row.empty()) {
            write_all("HTTP/1.1 403 Forbidden\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
            throw Error("auth-rejected: bearer refused");
        }
        key=fields["sec-websocket-key"];
        if (!start.starts_with("GET /") || !start.ends_with(" HTTP/1.1") || fields["host"].empty() ||
            fields["sec-websocket-version"]!="13" || !contains(protocol,"rutis.5") ||
            key.size()!=24 || !key.ends_with("==") ||
            key.substr(0,22).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/")!=key.npos) {
            write_all("HTTP/1.1 426 Upgrade Required\r\nSec-WebSocket-Version: 13\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
            throw Error("incompatible: expected rutis.5, upgrade the client SDK");
        }
        write_all("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Protocol: rutis.5\r\nSec-WebSocket-Accept: "+proof(key)+"\r\n\r\n");
        return row;
    }
    void frame(int op,const std::string& payload) {
        std::string out(1,char(128+op));
        size_t n=payload.size();
        int bytes=n<126 ? 0 : n<=65535 ? 2 : 8;
        out+=char((client ? 128 : 0)+(bytes ? bytes==2 ? 126 : 127 : n));
        for (int i=bytes;i>0;--i) out+=char(n>>(8*(i-1)));
        if (client) {
            auto mask=random_bytes(4);
            out+=mask;
            auto base=out.size();
            out+=payload;
            for (size_t i=0;i<n;++i) out[base+i]^=mask[i%4];
        } else out+=payload;
        write_all(out);
    }
    void send_line(const std::string& line) override {
        if (line.size()>limit) throw Error("frame exceeds 16 MiB");
        frame(1,line);
    }
    bool closing=false;
    void close_session(unsigned code) noexcept override {
        if (closing) return;
        closing=true;
        try {
            std::string payload;
            payload+=char(code>>8);
            payload+=char(code);
            frame(8,payload);
        } catch (...) {}
    }
    bool ready() const override { return buffer.size()>=2 && (uint8_t(buffer[1])&127)<126 &&
        buffer.size()>=size_t((client ? 2 : 6)+(uint8_t(buffer[1])&127)); }
    bool parse(std::string& line) {
        while (buffer.size()>=2) {
            unsigned a=uint8_t(buffer[0]), b=uint8_t(buffer[1]), op=a&15;
            bool fin=a&128;
            if ((a&112) || bool(b&128)==client || (op>=8 && (!fin || (b&127)>125)))
                throw Error("malformed WebSocket frame");
            uint64_t n=b&127;
            size_t length=n==126 ? 2 : n==127 ? 8 : 0;
            auto start=2+length+(client ? 0 : 4);
            if (buffer.size()<start) return false;
            if (length) {
                n=0;
                for (size_t i=0;i<length;++i) n=(n<<8)+uint8_t(buffer[2+i]);
                if (n<126 || (length==8 && n<=65535)) throw Error("invalid frame length");
            }
            if (n>limit || (op<8 && n+parts.size()>limit)) throw Error("frame exceeds 16 MiB");
            if (buffer.size()<start+n) return false;
            auto s=buffer.substr(start,n);
            if (!client) for (size_t i=0;i<n;++i) s[i]^=buffer[start-4+i%4];
            buffer.erase(0,start+n);
            last=Clock::now();
            if (op==8) {
                close_session(n>=2 ? uint8_t(s[0])*256+uint8_t(s[1]) : 1000);
                if (n>=2 && uint8_t(s[0])==15 && uint8_t(s[1])==163) throw Error("auth-rejected: identity");
                if (n>=2 && uint8_t(s[0])==15 && uint8_t(s[1])==162) throw Error("replaced by a new connection");
                throw Error("connection closed");
            }
            if (op==9) { frame(10,s); continue; }
            if (op==10) continue;
            if (op!=(fragment ? 0u : 1u)) throw Error("expected WebSocket text");
            parts+=s;
            fragment=!fin;
            if (fin) { line=std::exchange(parts,{}); return true; }
        }
        return false;
    }
    bool read_line(std::string& line, Millis ms) override {
        auto until=Clock::now()+ms;
        do {
            if (cancelled) check();
            auto now=Clock::now();
            if (!cancelled && now-last>=timeout) throw Error("heartbeat timeout");
            if (!cancelled && now-ping>=interval) { frame(9,""); ping=now; }
            if (parse(line)) return true;
            if (more()) { if (parse(line)) return true; }
            else if (ms.count()>0) wait(sock.fd,false,20);
        } while (Clock::now()<until);
        return false;
    }
};
struct Work final : Attempt {
    std::atomic_bool done{false},stop{false};
    Result result;
    std::thread worker;
    Work(std::unique_ptr<Wire> socket,Address address,std::shared_ptr<SSL_CTX> tls,Routes routes,
         std::string row,std::string token,std::string hello) {
        worker=std::thread([this,w=std::move(socket),address,tls,routes,row,token,hello]() mutable {
            try {
                w->cancelled=&stop;
                if (!row.empty()) {
                    result.row=row;
                    w->open(address);
                    if (address.tls) tls=context({},{});
                }
                w->secure(tls.get(),address.host);
                auto accepted=w->upgrade(address,routes,token);
                if (row.empty()) result.row=accepted;
                w->send_line(hello);
                if (!w->read_line(result.hello,5s)) throw Error("hello timed out");
                w->last=w->ping=Clock::now();
                w->cancelled=nullptr;
                result.stream=std::move(w);
            } catch (const std::exception& e) { result.error=e.what(); }
            done.store(true);
        });
    }
    ~Work() override { stop.store(true); if (worker.joinable()) worker.join(); }
    bool finished() const override { return done.load(); }
    Result take() override { worker.join(); return std::move(result); }
};
struct Server final : Listener {
    Handle socket;
    Address address;
    std::shared_ptr<SSL_CTX> tls;
    Server(const std::string& spec,const std::string& cert,const std::string& key) :
        address(spec,true,!cert.empty()) {
        if (key.empty()!=cert.empty()) throw Error("listener needs both cert and key");
        if (address.tls) tls=context(cert,key);
        Addresses all(address);
        for (auto ai=all.first;ai;ai=ai->ai_next) {
            socket.reset(open_socket(ai->ai_family));
            if (socket.fd==bad) continue;
            nonblocking(socket.fd);
            int one=1;
#if defined(_WIN32) || defined(__ftl_windows__)
            setsockopt(socket.fd,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,reinterpret_cast<const char*>(&one),sizeof(one));
#else
            setsockopt(socket.fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
#endif
            if (bind(socket.fd,ai->ai_addr,Len(ai->ai_addrlen)) || listen_socket(socket.fd,64)) continue;
            unsigned char bytes[128]{};
            Len n=sizeof(bytes);
            if (getsockname(socket.fd,reinterpret_cast<sockaddr*>(bytes),&n)) throw Error("listener address unavailable");
            bound=spec.substr(0,spec.rfind(':')+1)+std::to_string(bytes[2]*256+bytes[3]);
            return;
        }
        throw Error("cannot listen on "+spec);
    }
    std::unique_ptr<Attempt> accept(const Routes& routes,const std::string& hello) override {
        auto fd=accept_socket(socket.fd,nullptr,nullptr);
        if (fd==bad) {
            if (again()) return {};
            throw Error("listener accept failed");
        }
        Handle accepted;
        accepted.reset(fd);
        auto w=std::make_unique<Wire>();
        w->sock.reset(std::exchange(accepted.fd,bad));
        nonblocking(fd);
        return std::make_unique<Work>(std::move(w),address,tls,routes,"","",hello);
    }
};
}
void validate(const std::string& address,bool listener,bool tls) { Address parsed(address,listener,tls); }
std::shared_ptr<Listener> listen(const std::string& a,const std::string& cert,const std::string& key) {
    return std::make_shared<Server>(a,cert,key);
}
std::unique_ptr<Attempt> dial(const std::string& row,const std::string& a,const std::string& token,const std::string& hello) {
    return std::make_unique<Work>(std::make_unique<Wire>(),Address(a,false),nullptr,Routes{},row,token,hello);
}
} // namespace rutis::net
