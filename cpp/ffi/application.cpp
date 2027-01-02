#include "application.hpp"

namespace rutis::ffi {
// While a synchronous FFI call waits, callbacks return to that caller's
// thread. A nested callback may call off/emit/status again on the owner.
// Only the two participants can use this rendezvous. No global lock is held
// around plugin code, callbacks or shutdown.
namespace {
thread_local Application* calling=nullptr;
thread_local Exchange* client=nullptr;
struct SetClient {
    Application* previous=calling;
    Exchange* exchange=client;
    SetClient(Application* app,Exchange* gate) {calling=app; client=gate;}
    ~SetClient(){calling=previous;client=exchange;}
};
}
struct Exchange {
    std::mutex lock;
    std::condition_variable wake;
    Cleanup queue[2];
    bool complete=false;
    void signal(bool& ready) {
        std::lock_guard guard(lock);
        ready=true;
        wake.notify_all();
    }
    void wait(bool& ready,int here) {
        std::unique_lock guard(lock);
        while (!ready) {
            wake.wait(guard,[&]{return ready || queue[here];});
            if (ready) break;
            auto work=std::exchange(queue[here],{});
            guard.unlock();
            work();
            guard.lock();
        }
    }
    void relay(int here,const Cleanup& action) {
        bool ready=false;
        std::exception_ptr error;
        {
            std::lock_guard guard(lock);
            if (queue[1-here]) throw Fault(3005,"callback already pending");
            queue[1-here]=[&] {
                try { action(); } catch (...) {error=std::current_exception();}
                signal(ready);
            };
            wake.notify_all();
        }
        wait(ready,here);
        if (error) std::rethrow_exception(error);
    }
};
Application::Application() {
    thread=std::thread([this]{loop();});
}
Application::~Application() {
    close();
    if (thread.joinable()) thread.join();
}
bool Application::can_drop() const {return calling!=this;}
void Application::close() {
    if (closing.exchange(true)) return;
    std::lock_guard guard(mutex);
    if (host) host->request_stop();
    available.notify_all();
}
void Application::submit(const Cleanup& job) {
    std::lock_guard guard(mutex);
    if (closing.load()) throw Fault(2007,"host closed");
    if (jobs.size()>=1024) throw Fault(5002,"host command queue full");
    jobs.push_back(job);
    available.notify_one();
}
bool Application::pump_job() {
    Cleanup job;
    {
        std::lock_guard guard(mutex);
        if (jobs.empty()) return false;
        job=std::move(jobs.front());
        jobs.pop_front();
    }
    job();
    return true;
}
void Application::loop() {
    SetClient worker(this,nullptr);
    try {
        auto instance=std::make_unique<Host>();
        std::lock_guard guard(mutex);
        host=std::move(instance);
    } catch (...) {failure=std::current_exception();}
    for (;;) {
        if (pump_job()) continue;
        if (closing.load()) break;
        try {
            if (!failure && !closed && host) step(0ms);
        } catch (const std::exception& e) {
            failure=std::current_exception();
            announce({{"kind","kernel_error"},{"message",e.what()}});
        }
        std::unique_lock guard(mutex);
        if (jobs.empty() && !closing.load())
            available.wait_for(guard,closed || failure ? 500ms : pipes.empty() ? 3ms : 1ms);
    }
    while (pump_job()) {}
    if (host && !closed) try {stop(10s);} catch (...) {}
    std::unique_ptr<Host> retiring;
    {std::lock_guard guard(mutex);retiring=std::move(host);}
}
Json Application::run(const Job& job,bool reentrant) {
    Json result;
    auto invoke=[&] {
        if (failure) std::rethrow_exception(failure);
        if (closing || closed) throw Fault(2007,"host closed");
        if (depth>=64) throw Fault(3005,"callback recursion limit");
        ++depth;
        struct Reset {unsigned& n; ~Reset(){--n;}} reset{depth};
        result=job(*this);
    };
    if (calling==this) {
        if (!reentrant) throw Fault(3005,"operation cannot re-enter this host");
        if (client) client->relay(0,invoke);
        else invoke();
        return result;
    }
    auto gate=std::make_shared<Exchange>();
    SetClient current(this,gate.get());
    std::exception_ptr error;
    submit([&,gate] {
        auto previous=std::exchange(active,gate.get());
        try {invoke();} catch (...) {error=std::current_exception();}
        active=previous;
        gate->signal(gate->complete);
    });
    gate->wait(gate->complete,0);
    if (error) std::rethrow_exception(error);
    return result;
}
void Application::callback(const Cleanup& action) {
    if (active) active->relay(1,action);
    else action();
}
void Application::checkpoint() {
    if (closing || closed) throw Fault(2007,"host closed");
}
Json Application::call(const std::string& name,const std::string& method,const Json& args,const Token& token) {
    if (token && token->cancelled) throw Fault(1005,"call cancelled before dispatch");
    pending.push_back({name,method,Clock::now()});
    struct Pop {std::vector<Pending>& list; ~Pop(){list.pop_back();}} pop{pending};
    auto invoked=host->call_async(name,method,args);
    while (!invoked->done.load()) {
        if ((token && token->cancelled) || closing || closed) {
            invoked->cancelled->store(true);
            checkpoint();
            throw Fault(1005,"call cancelled, outcome unknown");
        }
        step(1ms);
        if (!invoked->done && depth<8) pump_job();
    }
    try {return invoked->get();}
    catch(const Fault&) {throw;}
    catch(const std::exception& e) {
        std::string msg=e.what();
        if (msg.find("is not available")!=msg.npos) throw Fault(3001,msg);
        if (msg.find("has no method")!=msg.npos) throw Fault(3002,msg);
        throw Fault(3004,msg);
    }
}
void Application::watch(std::shared_ptr<Watch> watcher) {
    std::erase_if(watchers,[](auto& w){return w.expired();});
    if (watchers.size()>=1024) throw Fault(5002,"too many host watchers");
    watchers.push_back(watcher);
}
void Application::announce(Json data) {
    for (auto it=watchers.begin();it!=watchers.end();) {
        if (auto watcher=it->lock()) {watcher->event(data); ++it;}
        else it=watchers.erase(it);
    }
}
bool Shuttle::step() {
    auto move=[](Endpoint& from,Endpoint& to,std::optional<std::string>& saved){
        if (!saved) {
            std::string data;
            auto r=from->take(data,Clock::now());
            if (r==Read::end) return false;
            if (r==Read::empty) return true;
            saved=std::move(data);
        }
        if (to->send(*saved,Clock::now())) saved.reset();
        return true;
    };
    try {return move(shared,channel,inward) && move(channel,shared,outward);}
    catch (const std::exception& e) {
        shared->end("rejected",e.what());
        channel->end("rejected",e.what());
        return false;
    }
}
void Shuttle::close() {shared->close();channel->close();}
void Application::pump_channels() {
    std::erase_if(pipes,[](Shuttle& p){if (p.step()) return false; p.close(); return true;});
}
void Application::step(Delay timeout) {
    host->poll(timeout);
}
Json Application::open(const Json& p,const std::string& route) {
    auto type=p.value("transport","memory");
    Endpoint endpoint;
    if (type=="memory") endpoint=channel_end(host->open_channel(route));
    else if (type=="shm") {
        auto capacity=ring_capacity(Json{{"ringCapacity",p.value("shmRingCapacity",Json(nullptr))}});
        auto pair=shared_pair(capacity);
        auto app=host->open_channel(route,capacity-4);
        pipes.push_back({pair.first,channel_end(std::move(app)),{},{}});
        endpoint=pair.second;
    } else invalid("unsupported transport");
    return std::to_string(add(endpoint));
}
Json Application::stop(Delay deadline) {
    if (closed) throw Fault(2007,"host closed");
    closed=true;
    for (auto& watcher : watchers) if (auto w=watcher.lock()) w->finish("completed");
    watchers.clear();
    auto result=host->shutdown_report(deadline);
    for (auto& p : pipes) p.close();
    pipes.clear();
    services.clear();
    events.clear();
    return result;
}
} // namespace rutis::ffi
