#pragma once
#include "pipe.hpp"

namespace rutis::ffi {
struct Watch {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Json> frames;
    Token abort;
    Json options;
    bool ended=false,exhausted=false;
    uint64_t seq=0;
    void event(Json data);
    void finish(const std::string& outcome,Json error=nullptr);
    std::optional<Json> next(uint64_t timeout);
private:
    void terminal(const std::string& outcome,Json error=nullptr);
};
struct Exchange;
struct Shuttle {
    Endpoint shared,channel;
    std::optional<std::string> inward,outward;
    bool step();
    void close();
};
struct FastMethod {
    RutisFastServiceCb callback;
    void* data;
    Names methods;
};
struct Application final : Resource {
    using Job=std::function<Json(Application&)>;
    Application();
    ~Application() override;
    void close() override;
    bool can_drop() const override;
    void submit(const Cleanup& action);
    Json run(const Job& job,bool reentrant=false);
    void callback(const Cleanup& action);
    void checkpoint();
    Json call(const std::string& name,const std::string& method,const Json& args,const Token&);
    void step(Delay timeout);
    void pump_channels();
    void announce(Json data);
    void watch(std::shared_ptr<Watch> watch);
    Json open(const Json& p,const std::string& route);
    Json stop(Delay budget);
    std::unique_ptr<Host> host;
    std::filesystem::path config,base;
    bool persist=false,closed=false;
    std::string local,local_anchor;
    std::map<std::string,std::shared_ptr<FastMethod>> services;
    std::map<uint64_t,std::string> events,phases;
    struct Pending {std::string service,method; Clock::time_point start;};
    std::vector<Pending> pending;
    std::string fast_service(const FastMethod&,const std::string&,const std::string&);
    Json operation(const std::string& op,const Json& p,const Token& token);
    Json status() const;
    Json diagnostics(const Json&) const;
private:
    std::atomic_bool closing{false};
    std::mutex mutex;
    std::condition_variable available;
    std::deque<Cleanup> jobs;
    std::thread thread;
    std::vector<std::weak_ptr<Watch>> watchers;
    std::vector<Shuttle> pipes;
    Exchange* active=nullptr;
    unsigned depth=0;
    std::exception_ptr failure;
    void loop();
    bool pump_job();
};
} // namespace rutis::ffi
struct RutisStream {std::shared_ptr<rutis::ffi::Watch> state;};
