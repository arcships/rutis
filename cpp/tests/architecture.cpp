#include "checked.hpp"
#include <rutis/host.hpp>
#include "../src/session.hpp"
#include "../src/dependencies.hpp"
#include <algorithm>
#include <deque>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>

using namespace rutis;
namespace {
void expect(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> void rejects(F fn, std::string message) {
    try { fn(); }
    catch (const std::exception& e) {
        if (std::string(e.what()).find(message)!=std::string::npos) return;
        throw;
    }
    throw std::runtime_error("expected rejection: " + message);
}

struct CustomExecutor final : Executor {
    std::atomic_uint submitted{0};
    void submit(Cleanup fn) override {
        ++submitted;
        std::thread(std::move(fn)).detach();
    }
};
void service_executor() {
    struct Once final : Executor {
        std::atomic_uint count{0};
        void submit(Cleanup run) override {
            if (++count==1) throw std::runtime_error("executor busy");
            std::thread(std::move(run)).detach();
        }
    };
    auto pool=std::make_shared<CustomExecutor>();
    auto target=std::make_shared<Once>();
    Core core(pool);
    Plugin p{"target","1",{},[target](Context ctx,const Json&){
        ctx.provide("direct",{{{"get","sync"}},[](auto&,auto&){return 3;},{},target});
        ctx.provide("normal",{{{"get","sync"}},[](auto&,auto&){return 4;}});
    }};
    core.reconcile_transactional({p});
    auto starts=pool->submitted.load();
    rejects([&]{core.call("direct","get");},"executor busy");
    expect(core.call("direct","get")==3,"service queue stalled after rejection");
    expect(target->count==2 && pool->submitted==starts,"extra worker handoff");
    expect(core.call("normal","get")==4 && pool->submitted==starts+1,"default executor lost");
    core.shutdown();
}
void migration() {
    auto pool=std::make_shared<CustomExecutor>();
    std::atomic_bool release{false};
    Core core(pool);
    Plugin p{"state","1",{},[&](Context ctx,const Json&){
        if (!ctx.previous_version()) ctx.save(7);
        ctx.provide("state",{{{"write","sync"},{"read","sync"}},[&,ctx](const std::string& m,auto&){
            if (m=="write") {
                while (!release.load() && !ctx.cancelled()) std::this_thread::yield();
                ctx.save(11);
            }
            return ctx.snapshot();
        }});
    }};
    p.state_family="counter";
    p.state_version=1;
    core.reconcile_transactional({p});
    auto call=core.call_async("state","write");
    p.revision="2";
    rejects([&]{core.reconcile_transactional({p});},"state busy");
    release=true;
    while (!call->done.load()) core.poll();
    expect(call->get()==11,"in-flight state writer lost");
    core.reconcile_transactional({p});
    expect(core.call("state","read")==11,"state transfer");
    p.state_family="other";
    core.reconcile_transactional({p});
    expect(core.call("state","read")==7,"cross-module state leak");
    expect(pool->submitted.load()>=6,"custom executor was bypassed");
    core.shutdown();
}

void cancelled_writer() {
    std::atomic_bool started{false},release{false},saved{false};
    Core core;
    core.set_call_timeout(std::chrono::seconds(10));
    Plugin p{"writer","1",{},[&](Context ctx,const Json&){
        if (!ctx.previous_version()) ctx.save(7);
        ctx.provide("writer",{{{"write","sync"},{"read","sync"}},[&,ctx](const std::string& m,auto&){
            if (m=="write") {
                started=true;
                // A native write can outlive the caller observing cancellation.
                auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);
                while (!release && std::chrono::steady_clock::now()<end) std::this_thread::yield();
                ctx.save(12);
                saved=true;
            }
            return ctx.snapshot();
        }});
    }};
    p.state_family="counter";
    p.state_version=1;
    core.reconcile_transactional({p});
    auto pending=core.call_async("writer","write");
    auto until=[&](auto ready) {
        auto end=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (!ready() && std::chrono::steady_clock::now()<end) core.poll();
        expect(ready(),"writer did not reach barrier");
    };
    until([&]{return started.load();});
    pending->cancelled->store(true);
    until([&]{return pending->done.load();});
    rejects([&]{pending->get();},"outcome unknown");
    p.revision="2";
    rejects([&]{core.reconcile_transactional({p});},"state busy");
    release=true;
    until([&]{return saved.load();});
    expect(core.call("writer","read")==12,"cancelled writer lost its last write");
    core.reconcile_transactional({p});
    expect(core.call("writer","read")==12,"cancel raced with snapshot");
    core.shutdown();
}

void graph() {
    constexpr int n = 4096;
    std::vector<Plugin> chain;
    int starts = 0;
    for (int i=n-1; i>=0; --i) {
        auto id = std::to_string(i);
        Plugin row{id,"1",i ? Names{std::to_string(i-1)} : Names{},[&,id](Context ctx,const Json&) {
            ++starts;
            ctx.provide(id,{{{"get","sync"}},[](auto&,auto&){ return 42; }});
        }};
        row.provides = {{id,{{"get","sync"}}}};
        chain.push_back(std::move(row));
    }
    auto plan = detail::analyze(chain);
    expect(plan.at(chain.front().id).blocked.empty(),"static reverse chain");
    Core core;
    core.reconcile(chain);
    expect(starts==n && core.rows_checked()<=2*n,"quadratic reverse chain");
    auto before = core.rows_checked();
    for (int i=0;i<100;++i) core.settle();
    expect(core.rows_checked()==before,"idle work");
    chain.front().revision="2";
    core.reconcile_transactional(chain);
    expect(starts==n+1 && core.rows_checked()==before+1,"unrelated services scheduled");
    chain[1].revision="3";
    core.reconcile_transactional(chain);
    expect(starts==n+3 && core.rows_checked()<=before+5,"wrong dependency closure");
    chain.back().inject.insert(chain.front().id);
    auto cycle = detail::analyze(chain);
    expect(cycle.at("0").blocked==Names{chain.front().id},"cycle not diagnosed");
}

void transaction() {
    int count=0, retired=0;
    std::optional<Context> saved;
    // Independent rows can clean up concurrently, even on a failed commit.
    std::mutex log_mutex;
    std::vector<std::string> log;
    auto record=[&](std::string entry) {
        std::lock_guard<std::mutex> guard(log_mutex);
        log.push_back(std::move(entry));
    };
    // The destructor can run callbacks during exception unwinding.
    // Keep their captured state alive until after the Core has stopped.
    Core core;
    auto after_retirement=[&] {
        // The bounded drain on both success and rejection may already have
        // returned while the outgoing generation is still running callbacks.
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (core.resources().at("retiring")!=0) {
            expect(std::chrono::steady_clock::now()<deadline,"retirement did not finish");
            core.settle();
        }
        std::lock_guard<std::mutex> guard(log_mutex);
        std::vector<std::string> entries;
        entries.swap(log);
        return entries;
    };
    Plugin counter{"counter","v1",{},[&](Context ctx,const Json&) {
        auto id = ++count;
        if (id==1) saved = ctx;
        ctx.provide("n",{{{"value","sync"}},[id,n=0](auto&,auto&) mutable {return id*100+(++n);}});
        ctx.effect([&,ctx,id]{ ctx.withdraw("n"); record("counter"+std::to_string(id)); });
    }};
    Plugin client{"client","v1",{"n"},[&](Context ctx,const Json&){
        ctx.effect([&,ctx,first=count==1]{
            if (first) {
                // Intentionally outlast the short post-commit drain.
                std::this_thread::sleep_for(Millis(80));
                retired=ctx.call("n","value").get<int>();
            }
            record("client");
        });
        ctx.provide("use",{{{"get","sync"}},[ctx](auto&,auto&){return ctx.call("n","value");}});
        if (count==2) throw std::runtime_error("consumer rejected");
    }};
    Plugin waiting{"waiting","1",{"extra"},[&](Context ctx,const Json&){
        ctx.effect([&]{record("waiting");});
    }};
    core.reconcile_transactional({counter,client,waiting});
    auto initial=core.diagnostics();
    expect(core.call("use","get")==101,"counter init");
    counter.revision="v2";
    rejects([&]{core.reconcile_transactional({counter,client,waiting});},"consumer rejected");
    expect(after_retirement()==std::vector<std::string>{"client","counter2"},"candidate disposal");
    expect(saved->active() && core.call("use","get")==102 && count==2,"lost old state");
    auto extra=Plugin{"extra","1",{},[](Context ctx,const Json&){
        ctx.provide("extra",{{{"get","sync"}},[](auto&,auto&){return 1;}});
    }};
    rejects([&]{core.reconcile_transactional({counter,client,waiting,extra},[]{
        throw std::runtime_error("store failed");
    });},"store failed");
    auto rollback=after_retirement();
    // Only the client depends on the counter. The waiting plugin may
    // finish first, last or between them, but must run exactly once.
    auto waiting_entry=std::find(rollback.begin(),rollback.end(),"waiting");
    expect(waiting_entry!=rollback.end(),"missing independent cleanup");
    rollback.erase(waiting_entry);
    expect(rollback==std::vector<std::string>{"client","counter3"},"rollback disposal");
    expect(core.call("use","get")==103 && !core.providers().contains("extra"),"commit rollback");
    for (auto& [id,d] : core.diagnostics())
        expect(d.generation==initial.at(id).generation && d.missing==initial.at(id).missing,"diagnostics changed");
    core.reconcile_transactional({counter,client,waiting});
    expect(after_retirement()==std::vector<std::string>{"client","counter1"},"reverse retirement");
    expect(retired==104 && core.take_errors().empty(),"cleanup lost old dependency");
    expect(!saved->active() && core.call("use","get")==401,"old withdrawal deleted new service");
    core.shutdown();
}

void publications() {
    std::optional<Context> provider;
    int starts=0, stops=0;
    Core core;
    Plugin p{"publisher","1",{},[&](Context ctx,const Json&){ provider=ctx; }};
    Plugin q{"subscriber","1",{"service"},[&](Context ctx,const Json&){
        ++starts;
        ctx.effect([&]{ ++stops; });
    }};
    core.reconcile({p,q});
    auto publish=[&]{ provider->provide("service",{{{"get","sync"}},[](auto&,auto&){return 7;}}); };
    publish();
    core.settle();
    provider->withdraw("service");
    publish();
    core.settle();
    expect(starts==2 && stops==1,"generation change not detected");
    provider->withdraw("service");
    core.settle();
    expect(stops==2 && core.diagnostics().at("subscriber").missing==Names{"service"},"dynamic withdrawal");
    publish();
    core.settle();
    expect(starts==3,"dynamic republish");
    core.shutdown();
}

void scopes() {
    auto noop=[](Context,const Json&){};
    Plugin p{"a","1",{},noop}, q{"b","1",{"x"},noop};
    p.provides={{"x",{{"get","sync"}}}};
    q.provides=Json::object();
    p.isolate={{"x","private"}};
    expect(detail::analyze({p,q}).at("b").missing==Names{"x"},"scope leaked");
    q.isolate=p.isolate;
    expect(detail::analyze({p,q}).at("b").missing.empty(),"same label unresolved");
    Plugin copy=p;
    copy.id="collision";
    rejects([&]{ detail::analyze({p,copy}); },"already provided");
    p.provides=nullptr;
    expect(detail::analyze({p,q}).at("b").dynamic==Names{"x"},"dynamic declaration");
    q.isolate.clear();
    expect(detail::analyze({p,q}).at("b").missing==Names{"x"},"unrelated announcement");
    p.provides={{"x",{{"get","bogus"}}}};
    rejects([&]{ detail::analyze({p,q}); },"invalid method kind");
    p.provides={{"x",{{"get","async"}}}};
    p.apply=[](Context ctx,const Json&){ctx.provide("x",{{{"get","sync"}},[](auto&,auto&){return 1;}});};
    Core core;
    rejects([&]{core.reconcile_transactional({p});},"declaration mismatch");
}

// No subprocess, socket, or operating-system event loop is needed.
struct Memory : Transport {
    std::deque<Json> replies;
    int version=5;
    void send_line(const std::string& line) override {
        auto frame=Json::parse(line);
        if (frame.at("op")=="hello") {
            replies.push_back({{"op","hello"},{"endpoint","memory"},{"version",version},{"capabilities",{"runtime"}}});
            return;
        }
        if (frame.at("op")=="cancel") return;
        auto data=frame.at("method")=="mount" ? Json{{"features",{"rows.v2","hosts","scopes"}}} : Json(42);
        replies.push_back({{"op","return"},{"id",frame.at("id")},{"value",{{"type","data"},{"value",data}}}});
    }
    bool read_line(std::string& line, Millis) override {
        if (!ready()) return false;
        line=replies.front().dump();
        replies.pop_front();
        return true;
    }
    bool ready() const override {return !replies.empty();}
};
void transport() {
    References refs;
    Memory wire;
    Session peer(wire,"memory","host",1,refs,{},[&](Millis){peer.receive();});
    peer.mount();
    expect(peer.control("probe")==42,"memory transport");
    Json value;
    bool done=false;
    peer.invoke_async("row","probe",Json::array(),false,{[&]{return done;},
        [&](Json data,std::exception_ptr error) {
            if (error) std::rethrow_exception(error);
            value=data;
            done=true;
        }});
    expect(!done && peer.in_flight()==1,"wire call completed inline");
    peer.receive();
    expect(done && value==42 && peer.in_flight()==0,"wire completion");
    peer.set_timeout(Millis(1));
    bool expired=false;
    peer.invoke_async("row","probe",Json::array(),false,{[]{return false;},
        [&](Json,std::exception_ptr e) {expired=bool(e);}});
    std::this_thread::sleep_for(Millis(5));
    peer.receive(); // The reply was buffered before cancellation and must be discarded.
    expect(expired && peer.in_flight()==0 && peer.fault.empty(),"late reply after timeout");
    peer.set_timeout(Millis(0));
    peer.dispose();
    wire.version=4;
    rejects([&]{Session bad(wire,"memory","host",2,refs,{},{});},"incompatible session");
}
} // namespace
int main() {
    try {
        RUTIS_CHECKED(service_executor);
        RUTIS_CHECKED(migration);
        RUTIS_CHECKED(cancelled_writer);
        RUTIS_CHECKED(graph);
        RUTIS_CHECKED(transaction);
        RUTIS_CHECKED(publications);
        RUTIS_CHECKED(scopes);
        RUTIS_CHECKED(transport);
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
}
