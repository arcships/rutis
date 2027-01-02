#include "engine.hpp"
#include "gc_timing.hpp"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

namespace rutis::embedded {
Value Engine::call(const std::string& service,const std::string& method,const Value& args) const {
    if (owner!=std::this_thread::get_id() || !current || current->cancelled())
        throw std::runtime_error("no active package invocation");
    // A shared leaf cannot re-enter a busy interpreter through another alias.
    if (detail::WaitPort::active==port) throw std::runtime_error("recursive view service call");
    if (shared) throw std::runtime_error("shared package cannot call other services");
    auto* previous=std::exchange(detail::WaitPort::active,port);
    struct Restore { detail::WaitPort* p; ~Restore(){detail::WaitPort::active=p;} } restore{previous};
    ++waiting;
    struct Finish { std::atomic_uint64_t& id; ~Finish(){++id;} } finish{waiting};
    return current->call(service,method,args);
}

// Core submits an admitted service job directly to the interpreter thread.
// The state outlives Lane if the final reference is dropped on that thread.
class Lane final : public Executor {
    struct State : detail::BufferOrigin, detail::BufferConsumer, detail::WaitPort {
        inline static thread_local State* local=nullptr;
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<Cleanup> queue;
        std::deque<Cleanup> requests;
        bool servicing=false;
        detail::Mailbox* listener{};
        void listening(detail::Mailbox* mailbox) override {
            std::lock_guard lock(mutex);
            listener=mailbox;
        }
        void service_one() override {
            Cleanup op;
            {
                std::lock_guard lock(mutex);
                if (requests.empty()) return;
                op=std::move(requests.front());
                requests.pop_front();
                pending=!requests.empty();
            }
            servicing=true;
            struct Reset { bool& flag; ~Reset(){flag=false;} } reset{servicing};
            op();
        }
        // Never wait with a foreign GIL or the lane mutex held. Timed-out
        // requests own their captures and cannot start a late write.
        Value query(std::function<Value()> work) {
            if (engine->owner==std::this_thread::get_id())
                throw std::runtime_error("recursive live view access");
            // A and B may simultaneously touch one another's objects. While
            // waiting, pump only data requests on the caller's own VM thread.
            // Never re-enter plugin dispatch.
            State* caller=local && !local->servicing &&
                local->engine && local->engine->current ? local : nullptr;
            struct Request {
                std::atomic_bool claimed=false;
                std::promise<Value> result;
                bool done=false;
            };
            auto request=std::make_shared<Request>();
            auto result=request->result.get_future();
            {
                std::lock_guard lock(mutex);
                if (!pins || requests.size()>=256) throw std::runtime_error("live view owner unavailable");
                requests.push_back([this,request,caller,work=std::move(work)] {
                    if (request->claimed.exchange(true)) return;
                    try {
                        request->result.set_value(work());
                    }
                    catch (...) { request->result.set_exception(std::current_exception()); }
                    if (caller) {
                        std::lock_guard lock(caller->mutex);
                        request->done=true;
                        caller->ready.notify_one();
                    }
                });
                pending=true;
                if (listener) listener->notify();
            }
            ready.notify_one();
            if (caller) {
                auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
                std::unique_lock lock(caller->mutex);
                while (!request->done) {
                    if (std::chrono::steady_clock::now()>=deadline) {
                        if (!request->claimed.exchange(true))
                            throw std::runtime_error("live view owner busy");
                        // A claimed operation must signal completion before
                        // the caller's lane or its captures can disappear.
                        deadline=std::chrono::steady_clock::time_point::max();
                    }
                    if (caller->pending) {
                        lock.unlock();
                        caller->service_one();
                        lock.lock();
                    } else caller->ready.wait_until(lock,deadline);
                }
            } else if (result.wait_for(std::chrono::seconds(2))==std::future_status::timeout &&
                !request->claimed.exchange(true))
                throw std::runtime_error("live view owner busy");
            return result.get();
        }
        bool stopping=false;
        bool gcRequested=false;
        using Consumer=std::weak_ptr<detail::BufferConsumer>;
        std::set<Consumer,std::owner_less<Consumer>> consumers;
        void request_gc() noexcept override {
            {std::lock_guard lock(mutex); if (stopping && !pins) return; gcRequested=true;}
            ready.notify_one();
        }
        void watch(const Consumer& target) override {
            auto live=target.lock();
            if (!live || live.get()==this) return;
            {
                std::lock_guard lock(mutex);
                if (consumers.insert(target).second)
                    std::erase_if(consumers,[](const Consumer& c){return c.expired();});
                if (!stopping) return;
            }
            live->request_gc();
        }
        struct Return { Cleanup release; Return* next=nullptr; };
        size_t pins=0;
        Return* returns=nullptr;
        // Allocate the callback node before export. The finalizer may run on
        // another language's GC thread and must never wait for the VM or allocate.
        struct Lease {
            std::shared_ptr<State> state;
            Return* node=nullptr;
            ~Lease() {
                if (!node) return;
                {
                    std::lock_guard lock(state->mutex);
                    node->next=state->returns;
                    state->returns=node;
                }
                state->ready.notify_one();
            }
        };
        std::unique_ptr<Engine> engine;
        // Called only on this lane, without the GIL. A plugin can perform
        // many synchronous outgoing calls before its outer invocation ends.
        void flush() {
            Return* pending;
            {
                std::lock_guard lock(mutex);
                pending=std::exchange(returns,nullptr);
                for (auto* p=pending;p;p=p->next) --pins;
            }
            while (pending) {
                std::unique_ptr<Return> item(pending);
                pending=pending->next;
                item->release();
            }
        }
        void run() {
            local=this;
            bool retired=false,collecting=false;
            using Clock=std::chrono::steady_clock;
            unsigned releaseRetry=100;
            auto nextRelease=Clock::time_point::max();
            for (;;) {
                Pause::flush();
                std::unique_lock lock(mutex);
                auto work=[&]{return pending || returns || !queue.empty() || gcRequested || collecting ||
                                     (stopping && (!retired || !pins));};
                // A consumer can drop its last JS reference after our first
                // retirement notification. Retry with backoff even when no
                // cycle exists. Do not hold this mutex across a peer wakeup.
                if (retired && pins && Clock::now()>=nextRelease) {
                    std::erase_if(consumers,[](const Consumer& c){return c.expired();});
                    auto targets=consumers;
                    nextRelease=consumers.empty() ? Clock::time_point::max() :
                        Clock::now()+std::chrono::milliseconds(releaseRetry);
                    releaseRetry=std::min(3200u,releaseRetry*2);
                    lock.unlock();
                    for (auto& weak:targets) if (auto target=weak.lock()) target->request_gc();
                    continue;
                }
                if (nextRelease==Clock::time_point::max()) ready.wait(lock,work);
                else if (!ready.wait_until(lock,nextRelease,work)) continue;
                if (pending) {
                    lock.unlock();
                    service_one();
                    continue;
                }
                if (returns) {
                    lock.unlock();
                    flush();
                    continue;
                }
                if (std::exchange(gcRequested,false)) collecting=!stopping || (retired && pins);
                if (collecting && queue.empty() && (!stopping || (retired && pins))) {
                    lock.unlock();
                    // Best effort, on the receiving VM's own thread. Reachable
                    // views keep the retiring interpreter pinned.
                    try {
                        Pause event(engine->pythonHeap()?"python":"node");
                        engine->collect();
                    } catch (...) {}
                    collecting=false;
                    continue;
                }
                if (queue.empty()) {
                    if (!pins) break;
                    retired=true;
                    nextRelease=Clock::now()+std::chrono::milliseconds(releaseRetry);
                    auto targets=consumers;
                    lock.unlock();
                    for (auto& weak:targets) if (auto target=weak.lock()) target->request_gc();
                    engine->retire();
                    continue;
                }
                auto job=std::move(queue.front());
                queue.pop_front();
                lock.unlock();
                job();
            }
            local=nullptr;
            engine.reset();
            Pause::flush();
        }
    };
    std::shared_ptr<State> state=std::make_shared<State>();
    std::thread thread;
public:
    std::map<std::string,Transfer> modes;
    Lane():thread([s=state]{s->run();}) {}
    ~Lane() override {
        bool held;
        { std::lock_guard lock(state->mutex); state->stopping=true; held=state->pins!=0; }
        state->ready.notify_one();
        if (held || thread.get_id()==std::this_thread::get_id()) thread.detach();
        else thread.join();
    }
    void submit(Cleanup task) override {
        {
            std::lock_guard lock(state->mutex);
            if (state->stopping) throw std::runtime_error("package executor stopped");
            state->queue.push_back(std::move(task));
        }
        state->ready.notify_one();
    }
    Value load(Factory create,const Spec& spec,bool shared) {
        auto opened=std::make_shared<std::promise<Value>>();
        auto result=opened->get_future();
        submit([s=state,create,spec,shared,opened] {
            try {
                if (!s->engine) {
                    s->engine=create();
                    s->engine->shared=shared;
                    s->engine->port=s.get();
                    s->engine->access=[state=s.get()](std::function<Value()> work) {
                        return state->query(std::move(work));
                    };
                    s->engine->origin=s;
                    s->engine->consumer=s;
                    s->engine->flush=[state=s.get()] { state->flush(); };
                    s->engine->retain=[weak=std::weak_ptr<State>(s)](Cleanup release) {
                        auto lease=std::make_shared<State::Lease>();
                        lease->state=weak.lock();
                        if (!lease->state) throw std::runtime_error("package already released");
                        std::lock_guard lock(lease->state->mutex);
                        if (lease->state->stopping && (!lease->state->servicing || !lease->state->pins))
                            throw std::runtime_error("package is retiring");
                        lease->node=new State::Return{std::move(release)};
                        ++lease->state->pins;
                        return lease;
                    };
                }
                auto methods=s->engine->open(spec);
                if (!methods.is_object() || methods.empty())
                    throw std::runtime_error("no public functions: "+spec.alias);
                opened->set_value(std::move(methods));
            } catch (...) {opened->set_exception(std::current_exception());}
        });
        modes[spec.alias]=spec.transfer;
        return result.get();
    }
    Value invoke(const Context& ctx,const std::string& alias,const std::string& name,const Value& args) {
        auto& engine=*state->engine;
        struct Reset { Engine& e; ~Reset(){e.current=nullptr;e.adaptiveReply=false;} } reset{engine};
        engine.current=&ctx;
        engine.transfer=modes.at(alias);
        engine.adaptiveReply=detail::LiveAccess::adaptiveReply(args);
        ++engine.invocation;
        return engine.invoke(alias,name,args);
    }
};

Transfer Engine::policy(const std::string& service,const std::string& method,bool force) {
    if (method=="__rutis_many") return Transfer::Copy;
    if (force) return Transfer::View;
    if (transfer!=Transfer::Automatic || !current) return transfer;
    // Core still performs the real binding and admission checks. The weak
    // cache never pins a service generation or grants a callable reference.
    auto found=peers.find(service);
    if (found!=peers.end() && !found->second.expired()) return Transfer::Automatic;
    auto peer=detail::ServiceProbe::bound(*current,service).lock();
    if (!peer || !dynamic_cast<Lane*>(peer.get())) return Transfer::Copy;
    if (peers.size()>=128) peers.clear();
    peers[service]=peer;
    return Transfer::Automatic;
}
struct Prepared {
    std::mutex lock;
    std::shared_ptr<Lane> first;
};
static RuntimeRegistry::Adapter adapter(Factory create,const std::string& backend) {
    return [=](const std::string& alias,const Value& settings,const std::filesystem::path& base) {
        auto modules=settings.value("modules",Value::object());
        if (!modules.contains(alias)) throw std::runtime_error("missing package settings: "+alias);
        auto& cfg=modules.at(alias);
        auto root=std::filesystem::canonical(detail::resolve_path(base,detail::path_of(cfg.at("root").text())));
        auto module=cfg.at("module").text();
        auto service=cfg.value("service",alias.c_str());
        if (alias.empty() || service.empty() || module.empty() || module.find('\0')!=module.npos ||
            service.find('\0')!=service.npos || service.starts_with("rutis/") || service.starts_with("internal/"))
            throw std::runtime_error("invalid package identity");
        auto mode=cfg.contains("views") ? (cfg.at("views").get<bool>() ? Transfer::View : Transfer::Copy)
                                        : Transfer::Automatic;
        Spec spec{alias,detail::utf8(root),module,mode};
        RuntimePlan plan;
        plan.entry=alias;
        if (cfg.contains("watch"))
            for (auto& path : cfg.at("watch"))
                plan.sources.push_back(detail::resolve_path(root,detail::path_of(path.text())));
        auto group=cfg.value("share","");
        const bool shared=!group.empty();
        const bool batch=cfg.value("batch",false);
        auto instantiate=[=](std::shared_ptr<Executor>& executor) {
            if (create==python) initialize_python();
            auto pending=std::make_shared<Prepared>();
            if (!executor) executor=std::make_shared<Lane>();
            pending->first=std::static_pointer_cast<Lane>(executor);
            auto exports=pending->first->load(create,spec,shared);
            auto methods=exports;
            if (batch) methods["__rutis_many"]="sync";
            Value schema={{"provides",{{service,methods}}}};
            return NativeModule{schema,[=](Context ctx,const Value&) {
                std::shared_ptr<Lane> lane;
                {std::lock_guard guard(pending->lock); lane=std::move(pending->first);}
                // Additional instances and restarts never borrow a live interpreter.
                if (!lane) {
                    lane=std::make_shared<Lane>();
                    if (lane->load(create,spec,shared)!=exports)
                        throw std::runtime_error("package exports changed: "+alias);
                }
                ctx.provide(service,{methods,[lane,ctx,alias,exports](const std::string& name,const Value& args){
                    // Validate the entire shape and public target before running any row.
                    if (name=="__rutis_many") {
                        if (args.size()!=2 || !args.at(0).is_string() || !exports.contains(args.at(0).text()))
                            throw std::runtime_error("unknown batch method");
                        const auto& rows=args.at(1);
                        if (!rows.is_array() || rows.size()>1024)
                            throw std::runtime_error("expected up to 1024 argument lists");
                        for (const auto& row : rows)
                            if (!row.is_array()) throw std::runtime_error("expected batch argument list");
                    }
                    return lane->invoke(ctx,alias,name,args);
                },{},lane});
            },1,backend};
        };
        if (shared) {
            plan.execution_group=spec.root+'\0'+group;
            plan.instantiate_grouped=instantiate;
        } else {
            plan.instantiate=[instantiate] {
                std::shared_ptr<Executor> executor;
                return instantiate(executor);
            };
        }
        return plan;
    };
}
}
namespace rutis {
void add_embedded_packages(RuntimeRegistry& registry) {
    registry.add("pypkg",embedded::adapter(embedded::python,"cpython"));
    registry.add("jspkg",embedded::adapter(embedded::node,"libnode"));
}
}
