#include "control.hpp"
#include "paths.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <list>
#include <map>
#include <thread>

namespace rutis::control {
using Paths=std::map<std::string,unsigned>;
unsigned endpoint_pid(const std::string& name,const std::string& prefix) {
    if (!name.starts_with(prefix) || name.size()==prefix.size() || name.size()>prefix.size()+10) return 0;
    uint64_t n=0;
    for (size_t i=prefix.size();i<name.size();++i) {
        auto c=name[i];
        if (c<'0' || c>'9') return 0;
        n=n*10+c-'0';
    }
    return n<=0x7fffffffu ? static_cast<unsigned>(n) : 0;
}
}
#if defined(_WIN32) || defined(__ftl_windows__)
#include "control_windows.hpp"
#else
#include "control_unix.hpp"
#endif

namespace rutis::control {
using namespace std::chrono_literals;
namespace fs=std::filesystem;
namespace {
using Clock=std::chrono::steady_clock;
constexpr size_t max_bytes=1024*1024;
constexpr size_t chunk=16384;
constexpr size_t capacity=64;
std::string identity(fs::path file) {
    std::error_code ec;
    auto abs=detail::full_path(file);
    auto canonical=fs::weakly_canonical(abs,ec);
    auto name=detail::utf8(ec?abs.lexically_normal():canonical);
#if defined(_WIN32) || defined(__ftl_windows__)
    for (auto& c : name) {
        if (c=='\\') c='/';
        else if (c>='A' && c<='Z') c+='a'-'A';
    }
#endif
    return name;
}
std::string key(const std::string& name) {
    // A short socket name, checked against the full path on each request.
    uint64_t h=14695981039346656037ull;
    for (unsigned char c : name) h=(h^c)*1099511628211ull;
    return std::to_string(h);
}
std::vector<std::string> targets(const fs::path& file) {
    if (!fs::is_directory(file)) return {identity(file)};
    return {identity(file/"rutis.json"),identity(file/"rutis.dev.json")};
}
std::string encode(const Json& json) {
    auto line=json.dump();
    if (line.size()>max_bytes) throw std::runtime_error("control message exceeds 1 MiB");
    return line+"\n";
}
Json report(Host& host,bool dev) {
    auto result=host.status();
    result["host_pid"]=pid();
    result["mode"]=dev?"dev":"run";
    return result;
}
bool send(Stream& io,std::string& out,size_t& cursor) {
    int n=io.write(out.data()+cursor,std::min(chunk,out.size()-cursor));
    if (n<0) return false;
    cursor+=n;
    if (cursor==out.size()) {
        out.clear();
        cursor=0;
    }
    return true;
}
struct Client {
    Stream io;
    std::shared_ptr<const Core::Call> call;
    bool watching=false,received=false;
    std::string in,out,previous;
    size_t cursor=0;
    Clock::time_point expiry=Clock::now()+5s;
    Clock::time_point due{};
    explicit Client(Stream&& stream):io(std::move(stream)) {}
    ~Client() {if (call && !call->done.load()) call->cancelled->store(true);}
    void respond(const Json& result) {
        out=encode({{"ok",true},{"value",result}});
        expiry=Clock::now()+5s;
    }
    bool step(Host& host,const std::string& project,bool dev,std::string& snapshot) {
        auto now=Clock::now();
        if (now>=expiry) return false;
        if (!out.empty()) return send(io,out,cursor);
        if (watching) expiry=Clock::time_point::max();
        char buffer[chunk];
        int n=io.read(buffer,sizeof(buffer));
        if (n<0 || (received && n!=0)) return false;
        try {
            if (!received) {
                if (n==0) return true;
                in.append(buffer,n);
                if (in.size()>max_bytes+1) throw std::runtime_error("control request exceeds 1 MiB");
                auto end=in.find('\n');
                if (end==in.npos) return true;
                received=true;
                if (end+1!=in.size()) throw std::runtime_error("only one request per connection");
                auto request=Json::parse(in);
                std::string{}.swap(in);
                if (request.at("project")!=project || request.at("host_pid")!=pid())
                    throw std::runtime_error("control project or PID mismatch");
                auto op=request.at("op").text();
                if (op=="status") respond(report(host,dev));
                else if (op=="watch") watching=true;
                else if (op=="call") {
                    call=host.call_async(request.at("service").text(),request.at("method").text(),request.at("args"));
                    expiry=Clock::time_point::max();
                } else throw std::runtime_error("unknown control operation");
            }
            if (call && call->done.load()) {
                auto result=std::move(call);
                respond(result->get());
            }
            if (watching && now>=due) {
                due=now+100ms;
                if (snapshot.empty()) snapshot=encode({{"ok",true},{"value",report(host,dev)}});
                if (previous!=snapshot) {
                    out=previous=snapshot;
                    expiry=now+5s;
                }
            }
        } catch (const std::exception& error) {
            received=true;
            watching=false;
            out=encode({{"ok",false},{"error",std::string(error.what()).substr(0,4096)}});
            expiry=now+5s;
        }
        return out.empty() || send(io,out,cursor);
    }
};
volatile std::sig_atomic_t interrupted=0;
struct Selection {
    std::string file;
    unsigned pid;
    Stream stream;
};
std::unique_ptr<Selection> choose(const std::vector<std::string>& files,unsigned number) {
    std::unique_ptr<Selection> selected;
    bool stale=false;
    for (auto& file : files) {
        for (auto& [path,no] : Endpoint::find(key(file))) {
            if (number && no!=number) continue;
            auto io=Endpoint::open(path,no);
            if (!io) {stale=true;continue;}
            if (selected) throw std::runtime_error("multiple running hosts, select --pid "+
                std::to_string(selected->pid)+" or --pid "+std::to_string(no));
            selected.reset(new Selection{file,no,std::move(io)});
        }
    }
#if defined(_WIN32) || defined(__ftl_windows__)
    // A second process may be serving another client. A busy named pipe
    // must never turn an ambiguous call into a call to the wrong host.
    if (stale) return {};
#endif
    if (!selected && !stale) throw std::runtime_error("no running host for this project and user");
    return selected;
}
void print(const Json& value,bool json,bool call) {
    if (json || call) {std::cout<<value.dump()<<std::endl;return;}
    std::cout<<value.at("mode").text()<<" pid "<<value.at("host_pid").dump()<<'\n';
    for (auto& [id,row] : value.at("rows").items()) {
        std::cout<<id<<": "<<row.at("state").text();
        if (!row.at("error").text().empty()) std::cout<<": "<<row.at("error").text();
        if (row.contains("missing") && !row.at("missing").empty()) std::cout<<" "<<row.at("missing").dump();
        std::cout<<'\n';
    }
    for (auto field : {"services","runtimes","connections","listeners","instances","last_reload","reload_failures"})
        if (value.contains(field)) std::cout<<field<<": "<<value.at(field).dump()<<'\n';
    std::cout<<std::flush;
}
}
struct Server::Impl {
    std::string project;
    bool dev;
    Endpoint endpoint;
    std::list<Client> clients;
    Impl(const fs::path& path,bool dev):project(identity(path)),dev(dev),endpoint(key(project)) {}
};
Server::Server(const fs::path& path,bool dev) : impl_(std::make_unique<Impl>(path,dev)) {}
Server::~Server()=default;
bool Server::step(Host& host) {
    auto& c=*impl_;
    for (unsigned i=0;i<8 && c.clients.size()<capacity;++i) {
        auto stream=c.endpoint.accept_one();
        if (!stream) break;
        c.clients.emplace_back(std::move(stream));
    }
    std::string snapshot;
    c.clients.remove_if([&](Client& client) {return !client.step(host,c.project,c.dev,snapshot);});
    for (auto& client : c.clients) if (!client.watching || !client.out.empty()) return true;
    return false;
}

int query(const std::vector<std::string>& args) {
    bool json=std::find(args.begin(),args.end(),"--json")!=args.end();
    try {
        std::signal(SIGINT,[](int){ interrupted=1; });
#ifdef SIGPIPE
        std::signal(SIGPIPE,SIG_IGN);
#endif
        auto& op=args.front();
        bool watch=op=="watch",call=op=="call",has_config=false;
        fs::path file=".";
        unsigned number=0;
        std::vector<std::string> position;
        std::chrono::milliseconds limit(call||watch?0:5000);
        for (size_t i=1;i<args.size();++i) {
            auto& arg=args[i];
            if (arg=="--json") continue;
            if (arg=="--config" || arg=="--pid" || arg=="--timeout") {
                if (++i==args.size()) throw std::runtime_error("missing value for "+arg);
                auto& s=args[i];
                if (arg=="--config") {
                    if (has_config) throw std::runtime_error("duplicate --config");
                    file=detail::path_of(s);
                    has_config=true;
                } else if (arg=="--pid") {
                    if (!(number=endpoint_pid(s,""))) throw std::runtime_error("invalid --pid");
                } else {
                    char* end=nullptr;
                    auto seconds=std::strtod(s.c_str(),&end);
                    if (*end || !std::isfinite(seconds) || seconds<=0 || seconds>86400)
                        throw std::runtime_error("--timeout: expected seconds above 0, at most 86400");
                    limit=std::chrono::milliseconds(std::max<int64_t>(1,static_cast<int64_t>(seconds*1000)));
                }
            } else if (arg.starts_with("--")) throw std::runtime_error("unknown option "+arg);
            else position.push_back(arg);
        }
        Json request={{"op",op}};
        if (call) {
            if (position.empty()) throw std::runtime_error("expected service.method");
            auto& target=position.front();
            auto dot=target.rfind('.');
            if (!dot || dot==target.npos || dot+1==target.size()) throw std::runtime_error("expected service.method");
            request["service"]=target.substr(0,dot);
            request["method"]=target.substr(dot+1);
            Json array=Json::array();
            for (size_t i=1;i<position.size();++i) array.push_back(Json::parse(position[i]));
            request["args"]=array;
        } else if (!position.empty()) {
            if (has_config || position.size()!=1) throw std::runtime_error("expected one project or configuration");
            file=detail::path_of(position.front());
        }
        auto now=Clock::now();
        auto deadline=limit.count()?now+limit:Clock::time_point::max();
        auto names=targets(file);
        std::unique_ptr<Selection> peer;
        while (!(peer=choose(names,number))) {
            if (interrupted) return 130;
            if (Clock::now()>=std::min(now+2s,deadline)) throw std::runtime_error("stale or busy control endpoint");
            std::this_thread::sleep_for(4ms);
        }
        request["project"]=peer->file;
        request["host_pid"]=peer->pid;
        auto out=encode(request);
        size_t cursor=0;
        std::string in;
        for (;;) {
            if (interrupted) return 130;
            if (Clock::now()>=deadline) throw std::runtime_error(call?
                "control call timed out (outcome unknown, not replayed)":"control query timed out");
            if (!out.empty() && !send(peer->stream,out,cursor))
                throw std::runtime_error("control connection lost while sending request");
            char buffer[chunk];
            int n=peer->stream.read(buffer,sizeof(buffer));
            if (n<0) throw std::runtime_error(call?"control closed (outcome unknown, not replayed)":"control closed");
            if (!n) {std::this_thread::sleep_for(3ms);continue;}
            in.append(buffer,n);
            for (;;) {
                auto end=in.find('\n');
                if (end==in.npos) break;
                auto response=Json::parse(in.substr(0,end));
                in.erase(0,end+1);
                if (response.at("ok")!=true) throw std::runtime_error(response.at("error").text());
                print(response.at("value"),json,call);
                if (!watch) return 0;
            }
            if (in.size()>max_bytes) throw std::runtime_error("control response exceeds 1 MiB");
        }
    } catch (const std::exception& e) {
        if (json) std::cout<<Json({{"error",e.what()}}).dump()<<std::endl;
        else std::cerr<<"rutis-host: "<<e.what()<<'\n';
        return 1;
    }
}
}
