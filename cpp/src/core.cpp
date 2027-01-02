#include "dependencies.hpp"
#include "transition.hpp"
#include "telemetry.hpp"
#include "reload.hpp"
#include "native.hpp"
#include <deque>
#include <mutex>

#include <algorithm>
#include <utility>

namespace rutis {
namespace {
using namespace detail;
struct RequiredUnavailable : std::runtime_error {
    std::string service;
    RequiredUnavailable(const std::string& name,const std::string& message)
        : std::runtime_error(message),service(name) {}
};
// Nested owner/worker callbacks restore the prior cancellation context.
thread_local const void* cleaning_owner=nullptr;
thread_local const Core::Call* running_call=nullptr;
struct CallScope {
    const Core::Call* saved=running_call;
    explicit CallScope(const Core::Call* current) {running_call=current;}
    ~CallScope() {running_call=saved;}
};
bool same(const Plugin& a, const Plugin& b) {
    return a.definition==b.definition && a.plugin_name==b.plugin_name && a.scope==b.scope &&
           a.state_family==b.state_family && a.state_version==b.state_version && a.host_adapter==b.host_adapter && a.revision == b.revision && a.config == b.config && a.inject == b.inject &&
           a.optional == b.optional && a.isolate == b.isolate &&
           a.provides == b.provides && a.announces == b.announces;
}
std::string reason() {
    try { throw; }
    catch (const std::exception& e) { return e.what(); }
    catch (...) { return "unknown exception"; }
}
std::string describe(std::exception_ptr error) {
    try { std::rethrow_exception(error); } catch (...) { return reason(); }
}
} // namespace

struct Disposer::Record {
    std::once_flag once;
    Cleanup cleanup;
    std::string registered_at;
    std::exception_ptr error;
};
Disposer::Disposer(Cleanup cleanup) : record_(std::make_shared<Record>()) {
    record_->cleanup = std::move(cleanup);
}
void Disposer::dispose() const {
    auto record = record_;
    if (!record) return;
    std::call_once(record->once, [&] {
        auto cleanup = std::move(record->cleanup);
        try { cleanup(); } catch (...) { record->error = std::current_exception(); }
    });
    if (record->error) std::rethrow_exception(record->error);
}

// Shared only by the owner while preparing a transaction. Cleanup errors
// from an unrelated retiring generation must not change its outcome.
struct Trial {
    size_t pending=0;
    std::vector<std::string> failures;
};
struct Context::Lifetime {
    std::shared_ptr<Trial> trial;
    Core::Impl* core = nullptr; // only dereferenced on the owner through mailbox
    std::shared_ptr<Mailbox> mailbox;
    Plugin spec;
    uint64_t generation = 0;
    std::vector<Disposer> effects;
    std::mutex site_mutex;
    std::string cleaning_at;
    std::string location() {
        std::lock_guard guard(site_mutex);
        return cleaning_at.empty()?std::string{}:" registered at "+cleaning_at;
    }
    std::vector<Cleanup> unsubscribe;
    Json saved;
    uint64_t previous=0;
    std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    std::map<uint64_t,Disposer> timers;
    std::map<std::string, uint64_t> bindings;
    Names exports;
    std::map<std::string,uint64_t> methods;
    std::map<std::string,std::shared_ptr<Service>> staged,owned;
    Names failed_reads;
    struct Entry {
        std::string owner;
        uint64_t generation;
        std::shared_ptr<Service> service;
        std::weak_ptr<Lifetime> provider;
    };
    std::map<std::string,Entry> retained;
    std::atomic_bool parked{false}, closing{false}, alive{true};
    bool starting=true, busy=false, cleaning=false;
    struct Job {
        Cleanup work;
        std::function<void(std::exception_ptr)> finish;
        std::shared_ptr<Executor> executor;
    };
    std::deque<Job> jobs;
    std::weak_ptr<Lifetime> waiting;
    std::shared_ptr<Core::Call> outbound;
    std::set<std::shared_ptr<Core::Call>> calls;
    std::vector<std::shared_ptr<Lifetime>> parents;
    size_t children=0;
    std::vector<std::string> failures;
    bool validated=false;
    Diagnostic terminal;
    // After mailbox closure each outstanding worker and each retiring
    // consumer releases one hold. Only the last one may clean up a provider.
    std::atomic_size_t holds{0};
    void abandon() {
        if (--holds) return;
        cleanup();
        for (auto& parent : parents) parent->abandon();
        parents.clear();
    }
    void cleanup() {
        auto previous_owner=cleaning_owner;
        cleaning_owner=this;
        while (!effects.empty()) {
            auto item=std::move(effects.back());
            effects.pop_back();
            {
                std::lock_guard guard(site_mutex);
                cleaning_at=item.record_?item.record_->registered_at:std::string{};
            }
            try { item.dispose(); }
            catch (...) { failures.push_back(spec.id + ": cleanup failed: " + reason()); }
        }
        {
            std::lock_guard guard(site_mutex);
            cleaning_at.clear();
        }
        cleaning_owner=previous_owner;
    }
};

struct Core::Impl {
    std::shared_ptr<detail::Recorder> recorder;
    struct Row {
        Plugin spec;
        Diagnostic diag;
        std::shared_ptr<Context::Lifetime> life;
        Json saved = nullptr;
        uint64_t previous = 0, failed_at = 0;
        bool refused=false;
        std::map<std::string,uint64_t> rejected = {};
    };
    using Life = Context::Lifetime;
    using Instance = std::shared_ptr<Life>;
    using Entry = Life::Entry;
    std::shared_ptr<Mailbox> mailbox=std::make_shared<Mailbox>();
    std::shared_ptr<Executor> workers;
    Subscribe subscribe;
    Dispatch events;
    Observe observe;
    explicit Impl(std::shared_ptr<Executor> executor)
        : workers(executor ? std::move(executor) : std::make_shared<Workers>()) {}
    std::map<uint64_t,Instance> retiring_jobs;
    std::map<std::string,size_t> stopping_rows;
    size_t active=0, completed=0;
    std::chrono::milliseconds call_timeout{0};
    std::vector<std::weak_ptr<Call>> deadlines;
    std::chrono::steady_clock::time_point stop_deadline=std::chrono::steady_clock::time_point::max();
    Cleanup pump,turn;
    using Clock = std::chrono::steady_clock;
    using Millis = std::chrono::milliseconds;

    // Executors may retain a copy of the submitted callable after it returns.
    // All copies share one ticket. Drain the ticket before publishing idle,
    // so no completed worker wrapper can keep a service or its image alive.
    struct RunningJob {
        Instance owner;
        Life::Job job;
    };
    void run(const Instance& life) {
        if (!transition::start(life->busy) || life->jobs.empty()) return;
        auto task=std::make_shared<RunningJob>(RunningJob{life,std::move(life->jobs.front())});
        life->jobs.pop_front();
        life->busy=true;
        ++active;
        auto complete_job=[task](std::exception_ptr error) {
            task->job.work={};
            auto box=task->owner->mailbox;
            if (!box->post([task,error=std::move(error)] {
                auto current=std::move(task->owner);
                auto job=std::move(task->job);
                task->job={};
                auto& core=*current->core;
                --core.active;
                current->busy=false;
                job.finish(error);
                core.run(current);
                core.try_cleanup(current);
            })) {
                auto abandoned=std::move(task->owner);
                task->job={};
                abandoned->abandon();
            }
        };
        auto execute=[task,complete_job] {
            CallScope reset(nullptr);
            std::exception_ptr error;
            try { task->job.work(); } catch (...) { error=std::current_exception(); }
            complete_job(std::move(error));
        };
        auto executor=task->job.executor ? task->job.executor : workers;
        try { executor->submit(std::move(execute)); }
        catch (...) { complete_job(std::current_exception()); }
    }
    void enqueue(const Instance& life,Cleanup work,std::function<void(std::exception_ptr)> finish,
                 std::shared_ptr<Executor> executor={}) {
        life->jobs.push_back({std::move(work),std::move(finish),std::move(executor)});
        run(life);
    }
    // Drain a snapshot of ready messages. In particular an interval or a
    // constantly posting worker cannot keep the loop in this turn forever.
    void ready() {
        expire_calls();
        for (unsigned i=0;i<256 && mailbox->pump(Millis(0));++i) {}
        settle();
    }
    void drain(Millis budget) {
        auto until=Clock::now()+budget;
        auto progress=completed;
        while (active && Clock::now()<until) {
            if (mailbox->pump(Millis(1))) {
                settle();
                // Keep processing a productive dependency chain.
                if (!stopping && progress!=completed) { progress=completed; until=Clock::now()+budget; }
            }
        }
    }
    std::map<std::string, Row> rows;
    using Services = std::map<std::string, Entry>;
    Services services;
    const Services* retiring = nullptr;
    Dependencies edges{true};
    std::string select_binding(const Plugin& spec,const std::string& name) const {
        if (spec.scope.empty()) return key(spec,name);
        auto keys=binding_keys(spec,name);
        for (auto& candidate : keys) if (services.contains(candidate)) return candidate;
        return keys.back();
    }
    bool bound_to(const std::string& id,const std::string& service) const {
        auto row=rows.find(id);
        if (row==rows.end() || !row->second.life) return false;
        auto& spec=row->second.life->spec;
        return spec.scope.empty() || key(spec,service.substr(0,service.find('\0')))==service;
    }
    std::map<uint64_t,std::string> started;
    std::vector<std::string> errors;
    std::deque<std::string> queue;
    Names queued;
    struct Operation {
        std::string id;
        enum Kind { Restart, Update, Dispose } kind;
        Json config;
        std::shared_ptr<Completion> result;
    };
    std::deque<Operation> operations;
    std::mutex requests;
    std::map<std::string,std::shared_ptr<Completion>> disposing;
    std::map<std::string,std::vector<std::weak_ptr<std::atomic_bool>>> running;
    std::atomic_bool stopping{false};
    void track(const std::string& id,const std::shared_ptr<std::atomic_bool>& flag) {
        std::lock_guard lock(requests);
        running[id].push_back(flag);
        if (stopping || disposing.contains(id)) flag->store(true);
    }
    void untrack(const std::string& id,const std::shared_ptr<std::atomic_bool>& flag) {
        std::lock_guard lock(requests);
        auto& list=running.at(id);
        std::erase_if(list,[&](auto& item){return item.lock()==flag;});
        if (list.empty()) running.erase(id);
    }
    std::shared_ptr<Completion> post(std::string id, Operation::Kind kind, Json value) {
        std::lock_guard lock(requests);
        if (kind==Operation::Dispose && disposing.contains(id)) return disposing.at(id);
        auto result=std::make_shared<Completion>();
        if (stopping) {
            result->error="core shut down";
            result->done=true;
            return result;
        }
        if (kind==Operation::Dispose) disposing[id]=result;
        // A config candidate can still fail validation. Never cancel its
        // old generation until the transaction actually commits.
        if (kind!=Operation::Update && running.contains(id))
            for (auto& item : running.at(id)) if (auto flag=item.lock()) flag->store(true);
        if (operations.empty()) mailbox->post([]{});
        operations.push_back({std::move(id),kind,std::move(value),result});
        return result;
    }
    struct Timer {
        Context owner;
        Clock::time_point due;
        std::chrono::milliseconds delay;
        std::shared_ptr<Cleanup> callback;
        std::shared_ptr<std::atomic_bool> cancelled;
        bool repeat;
    };
    std::map<uint64_t,Timer> timers;
    void tick() {
        auto now=Clock::now();
        std::vector<uint64_t> due;
        for (auto& [id,t] : timers)
            if (t.due<=now && t.owner.active() && !t.owner.cancelled() && !t.owner.lock()->starting)
                due.push_back(id);
        for (auto id : due) {
            auto it=timers.find(id);
            if (it==timers.end()) continue;
            auto timer=it->second;
            auto life=timer.owner.lock();
            it->second.due=Clock::time_point::max();
            if (!timer.repeat) {
                life->timers.erase(id);
                timers.erase(it);
            }
            auto finish=[this,id,life,delay=timer.delay](std::exception_ptr error) {
                if (error) errors.push_back(life->spec.id+": timer failed: "+describe(error));
                if (auto item=timers.find(id); item!=timers.end()) {
                    auto now=Clock::now();
                    auto left=std::chrono::duration_cast<Millis>(Clock::time_point::max()-now);
                    item->second.due=delay>left ? Clock::time_point::max() : now+delay;
                }
            };
            auto work=[life,fn=std::move(timer.callback),cancelled=timer.cancelled] {
                if (transition::fire(!life->cancelled->load(),cancelled->load())) (*fn)();
            };
            if (!life->spec.host_adapter) enqueue(life,std::move(work),finish);
            else {
                try { work(); } catch (...) { finish(std::current_exception()); continue; }
                finish({});
            }
        }
    }
    std::map<std::string,Diagnostic>* journal = nullptr;
    std::shared_ptr<Trial> trial;
    uint64_t serial = 0, checked = 0, publication_epoch=1;
    bool changing = false;
    std::vector<std::string> invoking;
    struct Guard {
        Impl& core;
        explicit Guard(Impl& c, bool allow_calls=false) : core(c) {
            if (c.changing || (!allow_calls && !c.invoking.empty()))
                throw std::logic_error("reentrant lifecycle change");
            c.changing = true;
        }
        ~Guard() { core.changing = false; }
    };

    const Entry* lookup(const std::string& name, uint64_t expected, bool parked) const {
        if (parked && retiring) {
            auto old = retiring->find(name);
            if (old!=retiring->end() && old->second.generation==expected) return &old->second;
        }
        auto it = services.find(name);
        if (it==services.end() || (expected && expected!=it->second.generation)) return nullptr;
        return &it->second;
    }
    const Entry* service_lookup(const std::string& name,uint64_t gen) const {
        detail::Measure measured(recorder,detail::Phase::lookup);
        auto found=lookup(name,gen,false);
        if (!found) measured.end(detail::Outcome::error);
        return found;
    }
    const Entry* binding(const Life& life,const std::string& name) const {
        auto bound=life.bindings.find(name);
        if (bound==life.bindings.end()) return nullptr;
        if (auto it=life.retained.find(name);it!=life.retained.end()) return &it->second;
        return lookup(key(life.spec,name),bound->second,life.parked);
    }
    static void complete(const std::shared_ptr<Call>& result,std::exception_ptr error) {
        if (result->done.load()) return;
        if (error) result->cancelled->store(true);
        result->exception=error;
        if (error) result->error=describe(error);
        result->done=true;
    }
    static void timeout_call(const std::shared_ptr<Call>& result) {
        if (result->done.load()) return;
        // An expiring owner claims a queued job before its worker can start it.
        const bool running=result->entered.exchange(true);
        complete(result,std::make_exception_ptr(std::runtime_error(running ?
            "native call timed out (outcome unknown)" : "native call timed out (not started)")));
    }
    void expire_calls() {
        const auto now=Clock::now();
        bool notify=false;
        std::erase_if(deadlines,[&](auto& weak) {
            auto result=weak.lock();
            if (!result || result->done.load()) return true;
            if (result->cancelled->load()) {
                bool entered=result->entered.exchange(true);
                complete(result,std::make_exception_ptr(std::runtime_error(entered?
                    "call cancelled (outcome unknown)":"call cancelled (not started)")));
            } else {
                if (result->deadline>now) return false;
                timeout_call(result);
            }
            notify=true;
            return true;
        });
        if (notify) mailbox->notify();
    }
    void invoke_native(const Instance& life,const Instance& caller,const std::shared_ptr<Service>& service,
                       const std::string& method,const Json& args,const std::shared_ptr<Call>& result) {
        if (life->calls.size()>=16) throw std::runtime_error("native service queue full");
        if (caller) {
            size_t depth=0;
            for (auto ptr=life;ptr;ptr=ptr->waiting.lock()) {
                if (ptr==caller) throw std::runtime_error("native call cycle");
                if (++depth>=64) throw std::runtime_error("call chain too deep");
            }
            caller->waiting=life;
            caller->outbound=result;
        }
        auto retained=caller && caller->closing.load();
        auto value=std::make_shared<Json>();
        life->calls.insert(result);
        enqueue(life,[life,service,value,method,args,retained,result] {
            if (result->entered.exchange(true) || result->done.load()) return;
            if (result->cancelled->load()) throw std::runtime_error("call cancelled (not started)");
            CallScope scope(result.get());
            if (!retained && life->cancelled->load()) throw std::runtime_error("plugin cancelled");
            *value=service->invoke(method,args);
        },[life,caller,result,value](std::exception_ptr error) {
            life->calls.erase(result);
            if (caller && caller->outbound==result) {
                caller->waiting.reset();
                caller->outbound.reset();
            }
            if (result->done.load()) return;
            result->value=std::move(*value);
            complete(result,error);
        },service->executor);
    }
    void route(const std::string& name,const std::string& method,const Json& args,const Entry* entry,
               const Instance& caller,const std::shared_ptr<Call>& result,bool async) {
        auto service=entry->service;
        if (!service->dynamic && !service->methods.contains(method))
            throw std::runtime_error(name.substr(0,name.find('\0'))+" has no method "+method);
        if (!args.is_array()) throw std::invalid_argument("arguments must be an array");
        auto life=entry->provider.lock();
        if (!life || !life->alive || life->cleaning) throw std::runtime_error("plugin context expired");
        // Per-generation diagnostics are constrained to declared methods.
        if (recorder && service->methods.contains(method)) {
            auto label=name.substr(0,name.find('\0'))+"."+method;
            if (life->methods.size()<256 || life->methods.contains(label)) ++life->methods[label];
        }
        if (invoking.size()>=64) throw std::runtime_error("call chain too deep");
        if (life->spec.host_adapter) {
            CallScope current(result.get());
            result->entered=true;
            if (async && service->start) {
                std::weak_ptr<Life> weak=life;
                life->calls.insert(result);
                AsyncSink sink{[result]{return result->done.load() || result->cancelled->load();},
                    [weak,result](Json value,std::exception_ptr error) {
                        if (auto p=weak.lock()) p->calls.erase(result);
                        if (result->done.load()) return;
                        result->value=std::move(value);
                        complete(result,error);
                    }};
                try {service->start(method,args,sink);}
                catch (...) {sink.finish(nullptr,std::current_exception());}
                return;
            }
            invoking.push_back(entry->owner);
            struct Scope { std::vector<std::string>& stack; ~Scope() { stack.pop_back(); } } scope{invoking};
            result->value=service->invoke(method,args);
            complete(result,{});
            return;
        }
        invoke_native(life,caller,service,method,args,result);
    }
    void call(const std::string& name,const std::string& method,const Json& args,const Entry* entry,
              const Instance& caller,const std::shared_ptr<Call>& result,bool async) {
        if (!entry) {
            const char* suffix=" is not available";
            auto message = "service "+name.substr(0,name.find('\0'));
            throw std::runtime_error(message+suffix);
        }
        route(name,method,args,entry,caller,result,async);
    }
    std::shared_ptr<Call> dispatch(const std::string& name,const std::string& method,const Json& args,
                                    const Entry* entry,const Instance& caller={},bool async=false,
                                    std::shared_ptr<const Caller> peer={}) {
        auto result=std::make_shared<Call>();
        if (caller) {
            auto who=std::make_shared<Caller>();
            auto ctx=Context(caller);
            auto& spec=caller->spec;
            who->owner=spec.id;
            who->row=spec.definition.empty() ? spec.id : spec.definition;
            who->plugin=spec.plugin_name.empty() ? "native:"+spec.id : spec.plugin_name;
            who->scope=spec.scope;
            who->generation=caller->generation;
            who->cleanup=caller->closing.load();
            who->active=[ctx]{return ctx.active();};
            who->effect=[ctx](Cleanup cleanup){return ctx.effect(std::move(cleanup));};
            result->caller=std::move(who);
        } else result->caller=std::move(peer);
        if (call_timeout.count()) result->deadline=Clock::now()+call_timeout;
        if (caller && caller->closing) result->deadline=std::min(result->deadline,stop_deadline);
        try { call(name,method,args,entry,caller,result,async); }
        catch (...) { complete(result,std::current_exception()); }
        if ((async || result->deadline!=Clock::time_point::max()) && !result->done.load()) {
            if (deadlines.size()>=256) expire_calls();
            deadlines.emplace_back(result);
        }
        return result;
    }
    Json wait(const std::shared_ptr<Call>& result) {
        auto deadline=std::min(stop_deadline,result->deadline);
        if (call_timeout.count()) deadline=std::min(deadline,Clock::now()+call_timeout);
        while (!result->done.load()) {
            if (Clock::now()>=deadline) {
                timeout_call(result);
                break;
            }
            mailbox->pump(Millis(1));
            if (stopping && stop_deadline==Clock::time_point::max() && !result->done.load()) {
                complete(result,std::make_exception_ptr(std::runtime_error("plugin cancelled")));
            }
            if (!changing && !result->done.load()) {
                if (pump) pump();
                if (invoking.empty()) turn();
            }
        }
        return result->get();
    }
    Json call_sync(const std::string& name,const std::string& method,const Json& args,uint64_t expected=0,
                   std::shared_ptr<const Caller> peer={}) {
        return wait(dispatch(name,method,args,service_lookup(name,expected),{},false,std::move(peer)));
    }
    void publish(Row& row,State state) {
        row.diag.state=state;
        if (observe) observe(row.spec.id,row.diag);
        if (!row.spec.observe) return;
        if (!row.spec.host_adapter && row.life) {
            auto life=row.life;
            enqueue(life,[life,d=row.diag]{if (life->validated) life->spec.observe(d); },[this,life](std::exception_ptr error) {
                if (error) errors.push_back(life->spec.id+": observer failed: "+describe(error));
            });
        } else if (row.spec.host_adapter) {
            try { row.spec.observe(row.diag); }
            catch (...) { errors.push_back(row.spec.id+": observer failed: "+reason()); }
        }
    }
    std::map<std::string,std::shared_ptr<Completion>> pending_disposals;
    void finish_stop(const Instance& life) {
        auto& id=life->spec.id;
        if (life->trial) {
            auto& batch=*life->trial;
            --batch.pending;
            batch.failures.insert(batch.failures.end(),life->failures.begin(),life->failures.end());
        }
        for (auto& failure : life->failures) errors.push_back(failure);
        if (auto it=pending_disposals.find(id);it!=pending_disposals.end()) {
            auto& result=*it->second;
            for (auto& failure : life->failures) {
                if (!result.error.empty()) result.error+='\n';
                result.error+=failure;
            }
            if (stopping_rows.at(id)==1) {
                std::lock_guard lock(requests);
                result.done=true;
                pending_disposals.erase(it);
                disposing.erase(id);
            }
        }
        untrack(id,life->cancelled);
        life->alive=false;
        retiring_jobs.erase(life->generation);
        if (!--stopping_rows.at(id)) {
            stopping_rows.erase(id);
            auto row=rows.find(id);
            if (row!=rows.end() && !row->second.life && row->second.diag.state==State::waiting)
                schedule(id);
        }
        for (auto& parent : life->parents) {
            --parent->children;
            try_cleanup(parent);
        }
        life->parents.clear();
    }
    void try_cleanup(const Instance& life) {
        if (!life->closing || life->cleaning || life->busy || !life->jobs.empty() || life->children) return;
        life->cleaning=true;
        auto cleanup=[life,metrics=recorder] {
            detail::Measure measured(metrics,detail::Phase::cleanup);
            auto before=life->failures.size();
            life->cleanup();
            measured.end(before==life->failures.size()?detail::Outcome::ok:detail::Outcome::error);
            if (life->validated && life->spec.observe) {
                try { life->spec.observe({State::disposed,{},{},life->generation}); }
                catch (...) { life->failures.push_back(life->spec.id+": observer failed: "+reason()); }
                if (life->terminal.state==State::failed) {
                    try { life->spec.observe(life->terminal); }
                    catch (...) { life->failures.push_back(life->spec.id+": observer failed: "+reason()); }
                }
            }
        };
        if (life->spec.host_adapter || (life->effects.empty() && !life->spec.observe)) {
            cleanup();
            finish_stop(life);
        } else enqueue(life,std::move(cleanup),[this,life](std::exception_ptr){ finish_stop(life); });
    }
    void stop(Row& row) {
        if (!row.life) return;
        auto life=row.life;
        started.erase(life->generation);
        life->closing=true;
        if (life->trial) ++life->trial->pending;
        for (auto& off : life->unsubscribe) off();
        life->unsubscribe.clear();
        life->cancelled->store(true);
        for (auto& call : life->calls)
            complete(call,std::make_exception_ptr(std::runtime_error("plugin cancelled")));
        if (life->outbound)
            complete(life->outbound,std::make_exception_ptr(std::runtime_error("plugin cancelled")));
        if (life->outbound || !life->calls.empty()) mailbox->notify();
        life->outbound.reset();
        life->waiting.reset();
        life->calls.clear();
        publish(row,State::stopping);
        for (auto& [id,item] : life->timers) timers.erase(id);
        life->timers.clear();
        // Retain exactly the generation the consumer saw. Dependency cleanup
        // waits only for its own children, never for an unrelated row.
        for (auto& [name,g] : life->bindings) {
            auto entry=binding(*life,name);
            if (!entry) continue;
            life->retained.emplace(name,*entry);
            if (!life->spec.inject.contains(name)) continue;
            if (auto parent=entry->provider.lock();parent && !parent->spec.host_adapter) {
                ++parent->children;
                life->parents.push_back(parent);
            }
        }
        if (!life->parked) {
            auto names=life->exports;
            for (auto& name : names) remove(*life,name);
        }
        life->staged.clear();
        ++stopping_rows[row.spec.id];
        retiring_jobs.emplace(life->generation,life);
        row.life.reset();
        row.diag.state=State::waiting;
        try_cleanup(life);
    }

    void schedule(const std::string& id) {
        if (queued.insert(id).second) queue.push_back(id);
    }
    void changed(const std::string& service) {
        ++publication_epoch;
        for (auto& id : edges.users(service)) schedule(id);
    }
    void remove(Context::Lifetime& life, const std::string& name, uint64_t generation=0) {
        if (life.parked || !life.exports.contains(name)) return;
        auto it = services.find(name);
        if (it==services.end() || (generation && generation!=it->second.generation)) return;
        life.exports.erase(name);
        services.erase(it);
        changed(name);
    }
    // Walk only the required consumers of the affected generations.
    Names closure(Names dirty) const {
        std::vector<std::string> todo(dirty.begin(),dirty.end());
        while (!todo.empty()) {
            auto id = std::move(todo.back());
            todo.pop_back();
            auto& life = rows.at(id).life;
            if (!life) continue;
            for (auto& name : life->exports)
                for (auto& user : edges.users(name))
                    if (bound_to(user,name) && dirty.insert(user).second) todo.push_back(user);
        }
        for (auto& id : invoking)
            if (dirty.contains(id)) throw std::runtime_error("cannot unload a row on its own call chain: " + id);
        return dirty;
    }
    using Rows = std::map<std::string,Row>;
    void retire(Rows& source, const Names& ids) {
        std::map<uint64_t,Row*,std::greater<>> reverse;
        for (auto& id : ids) {
            auto it = source.find(id);
            if (it!=source.end() && it->second.life)
                reverse.emplace(it->second.diag.generation,&it->second);
        }
        for (auto& [generation,row] : reverse) stop(*row);
    }
    void invalidate(const Names& roots) {
        auto dirty = closure(roots);
        for (auto& id : dirty) if (updating.contains(id)) discard(updating.at(id),"plugin cancelled");
        retire(rows,dirty);
        for (auto& id : dirty) schedule(id);
    }

    std::map<std::string,Row> candidates;
    std::map<std::string,std::shared_ptr<Completion>> transitions;
    void resolve(const std::string& id,const std::string& error={}) {
        auto it=transitions.find(id);
        if (it==transitions.end()) return;
        it->second->error=error;
        it->second->done=true;
        transitions.erase(it);
    }
    void install(const Instance& life,const std::string& k,std::shared_ptr<Service> service) {
        life->exports.insert(k);
        services.emplace(k,Entry{life->spec.id,++serial,std::move(service),life});
        changed(k);
    }
    // Config edits stage only the affected required-consumer closure. Its
    // private bindings are never visible to live callers or unrelated edits.
    struct Draft {
        std::string root;
        Names ids;
        Services publications;
        std::map<std::string,size_t> missing;
        std::map<std::string,uint64_t> previous;
        size_t pending=0;
        bool inactive=false;
    };
    std::map<std::string,std::shared_ptr<Draft>> updating;
    void discard(std::shared_ptr<Draft> draft,const std::string& error) {
        retire(candidates,draft->ids);
        for (auto& id : draft->ids) {
            candidates.erase(id);
            updating.erase(id);
            if (draft->inactive) schedule(id);
        }
        errors.push_back(draft->root+": "+error);
        resolve(draft->root,error);
    }
    void begin_update(Plugin spec,const std::shared_ptr<Completion>& op) {
        auto draft=std::make_shared<Draft>();
        draft->root=spec.id;
        draft->ids=closure({spec.id});
        draft->pending=draft->ids.size();
        draft->inactive=!rows.at(spec.id).life;
        for (auto& id : draft->ids) {
            auto& current=rows.at(id);
            if (updating.contains(id) || transitions.contains(id) || current.spec.host_adapter)
                throw std::runtime_error(id+": update conflict");
            draft->previous[id]=current.diag.generation;
            auto& missing=draft->missing[id];
            if (draft->inactive) continue;
            for (auto& name : current.spec.inject) {
                auto it=services.find(select_binding(current.spec,name));
                if (it==services.end()) throw std::runtime_error("candidate lost a required service");
                if (draft->ids.contains(it->second.owner)) ++missing;
            }
        }
        transitions[spec.id]=op;
        for (auto& id : draft->ids) {
            updating[id]=draft;
            candidates[id].spec=rows.at(id).spec;
        }
        candidates.at(draft->root).spec=std::move(spec);
        for (auto& [id,count] : draft->missing) if (!count) start(candidates.at(id),true);
    }
    void prepared(const Instance& life,std::exception_ptr error) {
        auto& id=life->spec.id;
        auto draft=updating.at(id);
        if (error || life->cancelled->load()) {
            discard(draft,error ? describe(error) : "plugin cancelled");
            return;
        }
        if (draft->inactive) {
            auto& row=rows.at(id);
            row.spec=life->spec;
            row.diag.state=State::waiting;
            untrack(id,life->cancelled);
            life->alive=false;
            candidates.erase(id);
            updating.erase(id);
            resolve(id);
            schedule(id);
            return;
        }
        if (!rows.at(id).life) {
            discard(draft,"plugin changed during update");
            return;
        }
        for (auto& [k,item] : life->staged) {
            if (draft->publications.contains(k)) {
                discard(draft,"duplicate candidate service");
                return;
            }
            draft->publications.emplace(k,Entry{id,++serial,item,life});
            for (auto& user : edges.users(k)) {
                if (!draft->ids.contains(user) || !bound_to(user,k)) continue;
                auto old=services.find(k);
                if (old==services.end() || !draft->ids.contains(old->second.owner)) continue;
                if (!--draft->missing.at(user)) start(candidates.at(user),true);
            }
        }
        for (auto& k : rows.at(id).life->exports) {
            if (life->staged.contains(k)) continue;
            for (auto& user : edges.users(k)) if (draft->ids.contains(user) && bound_to(user,k)) {
                discard(draft,"candidate lost a required service");
                return;
            }
        }
        if (--draft->pending) return;
        // Revalidate the snapshot at the single owner-thread commit point.
        for (auto& name : draft->ids) {
            auto& old=rows.at(name);
            auto& next=candidates.at(name).life;
            if (!old.life || old.diag.generation!=draft->previous.at(name) || next->cancelled->load()) {
                discard(draft,"plugin changed during update");
                return;
            }
            for (auto& required : next->spec.inject) if (!binding(*next,required)) {
                discard(draft,"candidate lost a required service");
                return;
            }
        }
        for (auto& [k,entry] : draft->publications) {
            auto old=services.find(k);
            if (old!=services.end() && !draft->ids.contains(old->second.owner)) {
                discard(draft,k.substr(0,k.find('\0'))+" is already provided by "+old->second.owner);
                return;
            }
        }
        retire(rows,draft->ids);
        for (auto& name : draft->ids) {
            auto& row=rows.at(name);
            row=std::move(candidates.at(name));
            candidates.erase(name);
            updating.erase(name);
            auto& next=row.life;
            next->starting=false;
            next->retained.clear();
            next->staged.clear();
            started.emplace(next->generation,name);
            publish(row,State::running);
        }
        for (auto& [k,entry] : draft->publications) {
            rows.at(entry.owner).life->exports.insert(k);
            changed(k);
        }
        services.merge(draft->publications);
        resolve(draft->root);
    }
    void applied(const Instance& life,std::exception_ptr error) {
        ++completed;
        if (life->closing) return;
        auto& spec=life->spec;
        auto& id=spec.id;
        if (candidates.contains(id) && candidates.at(id).life==life) {
            prepared(life,error);
            return;
        }
        auto& row=rows.at(id);
        if (life->cancelled->load()) {
            resolve(id,"plugin cancelled");
            return;
        }
        // Only a failed strict read can turn an apply error into waiting.
        // A successful apply whose inputs have changed cannot be published.
        bool lost=false;
        if (error) {
            try { std::rethrow_exception(error); }
            catch (const RowRefused&) { row.refused=true; }
            catch (const RequiredUnavailable& missing) {
                if (life->failed_reads.contains(missing.service) && spec.inject.contains(missing.service)) {
                    row.rejected[missing.service]=life->bindings.at(missing.service);
                    lost=true;
                }
            } catch (...) {}
        } else for (auto& name : spec.inject)
            if (!lookup(key(spec,name),life->bindings.at(name),false)) lost=true;
        std::string message=error ? describe(error) : "";
        for (auto& [k,item] : life->staged) {
            auto old=services.find(k);
            if (old!=services.end()) {
                message=k.substr(0,k.find('\0'))+" is already provided by "+old->second.owner;
                break;
            }
        }
        if (error || !message.empty() || lost) {
            if (!lost && !spec.host_adapter) life->terminal={State::failed,{},message,life->generation};
            stop(row);
            if (lost) schedule(id);
            else {
                row.diag.error=message;
                row.failed_at=serial;
                publish(row,State::failed);
                resolve(id,message);
            }
            return;
        }
        life->starting=false;
        for (auto& [k,item] : life->staged) install(life,k,std::move(item));
        life->staged.clear();
        publish(rows.at(id),State::running);
        resolve(id);
    }

    void start(Row& row,bool candidate=false) {
        row.refused=false;
        auto& spec=row.spec;
        row.diag={State::starting,{},{},++serial};
        auto life=std::make_shared<Life>();
        life->core=this;
        if (!candidate && journal) life->trial=trial;
        life->mailbox=mailbox;
        life->spec=spec;
        life->saved=std::move(row.saved);
        life->previous=std::exchange(row.previous,0);
        life->generation=row.diag.generation;
        row.life=life;
        if (!candidate) started.emplace(life->generation,spec.id);
        track(spec.id,life->cancelled);
        if (spec.host_adapter) publish(row,State::starting);
        for (auto* deps : {&spec.inject,&spec.optional}) {
            for (auto& name : *deps) {
                auto k=select_binding(spec,name);
                // Cleanup and late callbacks resolve the original binding even
                // if a more local provider has appeared in the meantime.
                if (!spec.scope.empty() && k.size()>name.size())
                    life->spec.isolate[name]=k.substr(name.size()+1);
                auto entry=services.find(k);
                if (candidate) {
                    auto& draft=*updating.at(spec.id);
                    auto next=draft.publications.find(k);
                    if (next!=draft.publications.end()) {
                        life->retained.emplace(name,next->second);
                        life->bindings[name]=next->second.generation;
                        continue;
                    }
                    if (entry!=services.end() && draft.ids.contains(entry->second.owner)) continue;
                }
                if (entry!=services.end()) life->bindings[name]=entry->second.generation;
            }
        }
        bool check_only=candidate && updating.at(spec.id)->inactive;
        auto work=[life,check_only,metrics=recorder] {
            auto& p=life->spec;
            if (!p.host_adapter && p.validate_config) p.validate_config(p.config);
            if (check_only) return;
            life->validated=true;
            if (!p.host_adapter && p.observe) {
                try { p.observe({State::starting,{},{},life->generation}); }
                catch (...) { life->failures.push_back(p.id+": observer failed: "+reason()); }
            }
            detail::Measure measured(metrics,detail::Phase::apply);
            if (!life->cancelled->load()) p.apply(Context(life),p.config);
            if (life->cancelled->load()) measured.end(detail::Outcome::cancelled);
        };
        if (!spec.host_adapter) enqueue(life,std::move(work),[this,life](std::exception_ptr error) {
            applied(life,error);
        });
        else {
            std::exception_ptr error;
            try { work(); } catch (...) { error=std::current_exception(); }
            applied(life,error);
        }
    }

    void settle() {
        while (!queue.empty()) {
            auto id = std::move(queue.front());
            ++checked;
            queue.pop_front();
            queued.erase(id);
            auto found = rows.find(id);
            if (found==rows.end()) continue;
            auto& row = found->second;
            if (!row.life && row.diag.state==State::failed) {
                // Removal alone, optionals and unrelated publications never retry.
                // A fresh required publication wakes the row once.
                for (auto& name : row.spec.inject) {
                    auto entry=services.find(select_binding(row.spec,name));
                    if (entry!=services.end() && entry->second.generation>row.failed_at) {
                        if (journal) journal->try_emplace(id,row.diag);
                        row.diag.state=State::waiting;
                        row.diag.error.clear();
                        break;
                    }
                }
            }
            if (row.life) {
                if (row.life->starting) continue;
                for (auto& name : row.spec.inject) {
                    auto provider = services.find(select_binding(row.spec,name));
                    if (provider==services.end() || provider->second.generation!=row.life->bindings.at(name)) {
                        invalidate({id});
                        break;
                    }
                }
            } else if (row.diag.state==State::waiting) {
                if (stopping_rows.contains(id) || updating.contains(id)) continue;
                if (journal) journal->try_emplace(id,row.diag);
                auto& missing = row.diag.missing;
                missing.clear();
                for (auto& name : row.spec.inject) {
                    auto provider=services.find(select_binding(row.spec,name));
                    auto rejected=row.rejected.find(name);
                    if (provider==services.end() || (rejected!=row.rejected.end() && rejected->second==provider->second.generation))
                        missing.insert(name);
                    else row.rejected.erase(name);
                }
                if (missing.empty()) start(row);
                else { publish(row,State::waiting); resolve(id); }
            }
        }
    }

    void reconcile(std::vector<Plugin>& desired, const Cleanup* commit,bool boot=false) {
        Guard guard(*this,true);
        Names ids, dirty, added;
        for (auto& spec : desired) {
            validate(spec);
            if (!ids.insert(spec.id).second) throw std::invalid_argument("duplicate row: " + spec.id);
            auto old = rows.find(spec.id);
            if (old!=rows.end() && !same(old->second.spec,spec)) dirty.insert(spec.id);
        }
        for (auto& [id,row] : rows)
            if (!ids.contains(id)) dirty.insert(id);
        dirty = closure(std::move(dirty));
        for (auto& id : dirty) {
            if (commit && rows.at(id).life && rows.at(id).life->starting)
                throw std::runtime_error(id+": startup pending");
            if (candidates.contains(id)) throw std::runtime_error(id+": update pending");
        }
        // Freeze only generations that will actually transfer a snapshot.
        // A busy generation can still commit its result. Never lose that write.
        if (commit) for (auto& p : desired) if (!p.state_family.empty() && dirty.contains(p.id)) {
            const auto& old=rows.at(p.id);
            if (old.life && old.spec.state_family==p.state_family &&
                !transition::stage(!old.life->closing,old.life->busy,!old.life->jobs.empty()))
                throw detail::StateBusy(p.id);
        }
        Rows parked;
        decltype(services) old_services;
        std::map<std::string,Diagnostic> previous;
        if (!commit) retire(rows,dirty);
        for (auto& id : dirty) {
            auto& row = rows.at(id);
            edges.detach(row.spec);
            if (row.life) {
                row.life->parked = true;
                for (auto& k : row.life->exports) old_services.insert(services.extract(k));
            }
            parked.insert(rows.extract(id));
        }
        if (commit) {
            trial=std::make_shared<Trial>();
            journal = &previous;
            retiring = &old_services;
        }
        struct Reset {
            Impl& core;
            ~Reset() { core.retiring=nullptr; core.journal=nullptr; core.trial.reset(); }
        } reset{*this};
        try {
            for (auto& spec : desired) {
                if (rows.contains(spec.id)) continue;
                auto id = spec.id;
                if (commit) added.insert(id);
                edges.attach(spec);
                Row incoming{std::move(spec),{},{}};
                auto old=parked.find(id);
                if (commit && !incoming.spec.state_family.empty() && old!=parked.end() &&
                    old->second.spec.state_family==incoming.spec.state_family) {
                    auto& prior=old->second;
                    incoming.saved=prior.life ? prior.life->saved : prior.saved;
                    incoming.previous=prior.life ? prior.spec.state_version : prior.previous;
                }
                rows.emplace(id,std::move(incoming));
                schedule(id);
            }
            for (auto& [k,entry] : old_services) changed(k);
            settle();
            if (!commit) return;
            if (boot) drain(Millis(15));
            else if (!previous.empty()) {
                auto deadline=Clock::now()+Millis(30000);
                while (std::any_of(previous.begin(),previous.end(),[&](auto& item){
                    auto& life=rows.at(item.first).life;
                    return life && life->starting && !life->spec.host_adapter;
                })) {
                    if (Clock::now()>=deadline) throw std::runtime_error("native transaction timed out");
                    mailbox->pump(Millis(1));
                    settle();
                }
            }
            journal = nullptr;
            for (auto& [id,row] : rows)
                if (row.diag.state==State::failed && !(boot && row.refused) && (added.contains(id) || previous.contains(id)))
                    throw std::runtime_error(id + ": " + row.diag.error);
            if (*commit) (*commit)();
        } catch (...) {
            journal = nullptr;
            if (!commit) throw;
            Names discard = added;
            for (auto& [id,diag] : previous) discard.insert(id);
            retire(rows,discard);
            for (auto& id : added) {
                edges.detach(rows.at(id).spec);
                rows.erase(id);
            }
            for (auto& [id,diag] : previous)
                if (!added.contains(id)) rows.at(id).diag = std::move(diag);
            for (auto& [id,row] : parked) {
                if (row.life) row.life->parked = false;
                edges.attach(row.spec);
            }
            rows.merge(parked);
            services.merge(old_services);
            auto end=Clock::now()+Millis(10000);
            while (trial->pending && Clock::now()<end) mailbox->pump(Millis(1));
            if (trial->pending || !trial->failures.empty()) {
                std::string message="RollbackFailed: "+reason();
                for (auto& failure : trial->failures) message+=" | "+failure;
                if (trial->pending) message+=" | candidate cleanup still running";
                throw std::runtime_error(message);
            }
            throw;
        }
        for (auto& [id,prior] : previous) if (auto& life=rows.at(id).life) life->trial.reset();
        retire(parked,dirty);
    }
};

std::shared_ptr<const Caller> Context::caller() {
    return running_call ? running_call->caller : nullptr;
}
Context::Context(const std::shared_ptr<Lifetime>& life) : life_(life) {}
std::shared_ptr<Context::Lifetime> Context::lock() const {
    auto life = life_.lock();
    if (!life || !life->alive) throw std::runtime_error("plugin context expired");
    return life;
}
std::string Context::id() const { return lock()->spec.id; }
Disposer Context::timer(std::chrono::milliseconds delay,Cleanup callback,bool repeat) const {
    auto life=lock();
    Disposer result;
    life->mailbox->sync([&] {
        if (!active() || !callback || delay.count()<0 || (repeat && delay.count()==0))
            throw std::logic_error("invalid timer");
        auto& core=*life->core;
        auto id=++core.serial;
        auto start=Core::Impl::Clock::now();
        if (delay>std::chrono::duration_cast<std::chrono::milliseconds>(Core::Impl::Clock::time_point::max()-start))
            throw std::logic_error("timer out of range");
        auto cancelled=std::make_shared<std::atomic_bool>(false);
        result=Disposer([weak=life_,id,cancelled] {
            // The job can already be in an instance's serial queue.
            cancelled->store(true);
            if (auto owner=weak.lock()) {
                auto erase=[owner,id] {
                    if (!owner->alive) return;
                    owner->core->timers.erase(id);
                    owner->timers.erase(id);
                };
                if (owner->mailbox->local()) erase();
                else owner->mailbox->post(erase);
            }
        });
        life->timers.emplace(id,result);
        core.timers.emplace(id,Core::Impl::Timer{*this,start+delay,delay,
            std::make_shared<Cleanup>(std::move(callback)),cancelled,repeat});
    });
    return result;
}
Disposer Context::timeout(std::chrono::milliseconds delay,Cleanup callback) const {
    return timer(delay,std::move(callback),false);
}
Disposer Context::interval(std::chrono::milliseconds period,Cleanup callback) const {
    return timer(period,std::move(callback),true);
}
Cancellation Context::cancellation() const {
    return Cancellation(lock()->cancelled,running_call ? running_call->cancelled : nullptr);
}
bool Context::cancelled() const {
    auto life=life_.lock();
    return !life || life->cancelled->load() || (running_call && running_call->cancelled->load());
}
Disposer Context::effect(Cleanup cleanup,SourceSite site) const {
    auto life=lock();
    Disposer result;
    life->mailbox->sync([&] {
        if (!active() || !cleanup) throw std::logic_error("cannot register cleanup");
        result=Disposer(std::move(cleanup));
        if (site.file && *site.file && site.line)
            result.record_->registered_at=std::string(site.file)+":"+std::to_string(site.line)+":"+std::to_string(site.column);
        life->effects.push_back(result);
    });
    return result;
}
Json Context::snapshot() const {
    auto life=lock();
    Json out;
    life->mailbox->sync([&]{out=life->saved;});
    return out;
}
void Context::save(Json state) const {
    auto life=lock();
    // A snapshot must survive the old code image and all its wire leases.
    (void)state.dump();
    life->mailbox->sync([&]{
        if (!active()) throw std::runtime_error("plugin context expired");
        life->saved=std::move(state);
    });
}
uint64_t Context::previous_version() const { return lock()->previous; }
void Context::on(const std::string& name,EventHandler fn,SourceSite site) const {
    on_route(name,[fn=std::move(fn)](const Json& args,const EventNext&){return fn(args);},site);
}
void Context::on_route(const std::string& name,EventRoute fn,SourceSite site) const {
    listen(name,std::move(fn),{},site);
}
void Context::listen(const std::string& name,EventRoute fn,ListenerOptions options,SourceSite site) const {
    if (!fn) throw std::invalid_argument("missing event listener");
    auto life=lock();
    life->mailbox->sync([&]{
        auto& core=*life->core;
        if (!active() || !core.subscribe) throw std::runtime_error("event bus unavailable");
        auto deliver=[ctx=*this,fn=std::move(fn)](const Json& args,const EventNext& next) {
            auto p=ctx.lock();
            if (!ctx.active()) throw std::runtime_error("plugin context expired");
            if (p->busy) throw std::runtime_error("native event cycle or busy listener");
            auto result=std::make_shared<Core::Call>();
            auto value=std::make_shared<Json>();
            EventNext resume;
            if (next) resume=[mailbox=p->mailbox,next]{
                Json result;
                mailbox->sync([&]{result=next();});
                return result;
            };
            p->core->enqueue(p,[fn,args,value,resume]{*value=fn(args,resume);},[value,result](std::exception_ptr e){
                if (!result->done.load()) {result->value=std::move(*value); Core::Impl::complete(result,e);}
            });
            return p->core->wait(result);
        };
        life->unsubscribe.push_back(core.subscribe(*this,name,std::move(deliver),options,site));
    });
}
Json Context::dispatch(const std::string& name,const std::string& mode,const Json& args) const {
    auto life=lock();
    Json result;
    const bool cleanup=cleaning_owner==life.get();
    life->mailbox->sync([&]{
        if ((!active() && !cleanup) || !life->core->events) throw std::runtime_error("event bus unavailable");
        result=life->core->events(name,mode,args);
    });
    return result;
}
void Core::instrument(std::shared_ptr<detail::Recorder> metrics) { impl_->recorder=std::move(metrics); }
void Core::set_events(Subscribe on,Dispatch dispatch,Observe observe) {
    impl_->observe=std::move(observe);
    impl_->subscribe=std::move(on);
    impl_->events=std::move(dispatch);
}
void Context::provide(std::string name,Service service) const {
    valid(name);
    auto life=lock();
    if (!service.invoke || !service.methods.is_object()) throw std::logic_error("cannot provide "+name);
    validate_methods(service.methods);
    auto& declared=life->spec.provides;
    if (declared.contains(name) && declared.at(name)!=service.methods)
        throw std::invalid_argument("service declaration mismatch: "+name);
    auto k=publication_key(life->spec,name);
    life->mailbox->sync([&] {
        if (!active() || cancelled()) throw std::logic_error("cannot provide "+name);
        auto& core=*life->core;
        auto item=std::make_shared<Service>(std::move(service));
        // External admission ends at stop. The provider's own cleanup stack
        // keeps this exact service only until its matching LIFO withdrawal.
        auto remember=[&] {
            if (life->spec.host_adapter) return;
            life->owned[name]=item;
            life->effects.push_back(Disposer([weak=life_,name,version=std::weak_ptr<Service>(item)] {
                if (auto self=weak.lock()) {
                    auto found=self->owned.find(name);
                    if (found!=self->owned.end() && found->second==version.lock()) self->owned.erase(found);
                }
            }));
        };
        if (life->starting && !life->spec.host_adapter) {
            if (!life->staged.emplace(k,item).second)
                throw std::runtime_error(name+" is already provided by "+id());
            remember();
            return;
        }
        if (auto old=core.services.find(k);old!=core.services.end())
            throw std::runtime_error(name+" is already provided by "+old->second.owner);
        remember();
        core.install(life,k,std::move(item));
    });
}
void Context::withdraw(const std::string& name) const {
    valid(name);
    auto life=lock();
    life->mailbox->sync([&] {
        if (!active()) return;
        auto k=publication_key(life->spec,name);
        life->staged.erase(k);
        life->owned.erase(name);
        life->core->remove(*life,k);
    });
}
bool Context::active() const {
    auto life=life_.lock();
    return life && life->alive && !life->parked && !life->closing;
}
bool Context::has(const std::string& name) const {
    auto life=lock();
    if (cleaning_owner==life.get() && life->owned.contains(name)) return true;
    bool result=false;
    life->mailbox->sync([&] { result=life->alive && life->core->binding(*life,name); });
    return result;
}
std::weak_ptr<Executor> detail::ServiceProbe::bound(const Context& ctx,const std::string& name) {
    auto life=ctx.lock();
    std::weak_ptr<Executor> executor;
    life->mailbox->sync([&] {
        if (life->alive) if (auto entry=life->core->binding(*life,name))
            executor=entry->service->executor;
    });
    return executor;
}
Json Context::methods(const std::string& name) const {
    auto life=lock();
    if (cleaning_owner==life.get() && life->owned.contains(name)) return life->owned.at(name)->methods;
    Json result;
    life->mailbox->sync([&] {
        auto entry=life->alive ? life->core->binding(*life,name) : nullptr;
        if (!entry) throw std::runtime_error("unavailable binding: "+name);
        result=entry->service->methods;
    });
    return result;
}
Json Context::require(const std::string& name,const std::function<bool(const Json&)>& check) const {
    auto life=lock();
    if (!life->spec.inject.contains(name)) throw std::invalid_argument("not a required service: "+name);
    Json declaration;
    life->mailbox->sync([&] {
        auto entry=life->core->binding(*life,name);
        if (entry) declaration=entry->service->methods;
    });
    if (!declaration.is_null() && (!check || check(declaration))) return declaration;
    life->mailbox->sync([&] {life->failed_reads.insert(name);});
    throw RequiredUnavailable(name,"unavailable binding: "+name);
}
Json Context::call(const std::string& name,const std::string& method,const Json& args) const {
    auto life=lock();
    if (cleaning_owner==life.get() && life->owned.contains(name)) {
        auto service=life->owned.at(name);
        if (service->executor || service->start) throw std::runtime_error("self cleanup requires a synchronous service");
        if (!service->dynamic && !service->methods.contains(method)) throw std::runtime_error(name+" has no method "+method);
        if (!args.is_array()) throw std::invalid_argument("arguments must be an array");
        return service->invoke(method,args);
    }
    std::shared_ptr<Core::Call> result;
    std::chrono::milliseconds timeout{};
    auto admit=[&] {
        if (!life->alive) throw std::runtime_error("plugin context expired");
        auto& core=*life->core;
        detail::Measure measured(core.recorder,detail::Phase::lookup);
        if (!life->bindings.contains(name)) throw std::runtime_error("unbound service: "+name);
        timeout=core.call_timeout;
        auto binding=core.binding(*life,name);
        measured.end(binding?detail::Outcome::ok:detail::Outcome::error);
        if (!binding && life->spec.inject.contains(name)) {
            life->failed_reads.insert(name);
            throw RequiredUnavailable(name,"service "+name+" is not available");
        }
        result=core.dispatch(name,method,args,binding,life);
    };
    bool expired=false;
    if (WaitPort::active && !life->mailbox->local()) {
        // The owner still admits every call. A short synchronous call can
        // wake the interpreter once on completion, instead of once more
        // immediately after admission. View requests also wake this wait.
        using namespace std::chrono;
        constexpr milliseconds firstWait{0};
        steady_clock::time_point started;
        std::atomic_bool admitted=false;
        std::exception_ptr error;
        auto mailbox=life->mailbox;
        if (!mailbox->post([&,mailbox] {
            try { admit(); } catch (...) { error=std::current_exception(); }
            started=steady_clock::now();
            const bool wake=error || result->done.load() || timeout!=firstWait;
            admitted=true;
            if (wake) mailbox->notify();
        },false)) throw std::runtime_error("plugin context expired");
        while (!mailbox->await(admitted,firstWait)) {}
        if (error) std::rethrow_exception(error);
        if (timeout.count()) {
            timeout-=duration_cast<milliseconds>(steady_clock::now()-started);
            expired=timeout.count()<=0;
        }
    } else {
        life->mailbox->sync(admit);
        if (life->mailbox->local()) return life->core->wait(result);
    }
    if (!result->done.load() && (expired || !life->mailbox->await(result->done,timeout))) {
        life->mailbox->sync([&] {
            Core::Impl::timeout_call(result);
            if (life->outbound==result) {
                life->outbound.reset();
                life->waiting.reset();
            }
        });
    }
    return result->get();
}

Core::Core(std::shared_ptr<Executor> executor) : impl_(std::make_unique<Impl>(std::move(executor))) { impl_->turn=[this]{poll();}; }
Core::~Core() { shutdown(); }
void Core::reconcile(std::vector<Plugin> desired) {
    reconcile_async(std::move(desired));
    Impl::Guard guard(*impl_,true);
    impl_->drain(Impl::Millis(500));
}
void Core::reconcile_async(std::vector<Plugin> desired) {
    impl_->reconcile(desired,nullptr);
}
void Core::load_initial(std::vector<Plugin> desired,Cleanup before_commit) {
    impl_->reconcile(desired,&before_commit,true);
}
void Core::reconcile_transactional(std::vector<Plugin> desired, Cleanup before_commit) {
    try { impl_->reconcile(desired,&before_commit); }
    catch (...) { impl_->drain(Impl::Millis(40)); throw; }
    if (!impl_->retiring_jobs.empty()) impl_->drain(Impl::Millis(40));
}
std::shared_ptr<const Core::Completion> Core::restart(std::string id) {
    return impl_->post(std::move(id),Impl::Operation::Restart,nullptr);
}
std::shared_ptr<const Core::Completion> Core::dispose(std::string id) {
    return impl_->post(std::move(id),Impl::Operation::Dispose,nullptr);
}
void Core::request_stop() {
    std::lock_guard lock(impl_->requests);
    if (!impl_->stopping) impl_->mailbox->post([]{});
    impl_->stopping=true;
    for (auto& [id,flags] : impl_->running)
        for (auto& flag : flags) if (auto live=flag.lock()) live->store(true);
}
std::shared_ptr<const Core::Completion> Core::update(std::string id, Json config) {
    return impl_->post(std::move(id),Impl::Operation::Update,std::move(config));
}
bool Core::pending() const {
    std::lock_guard lock(impl_->requests);
    return impl_->active || !impl_->operations.empty() || !impl_->queue.empty();
}
void Core::poll() {
    auto& core=*impl_;
    Impl::Guard guard(core,true);
    core.ready();
    if (!core.invoking.empty()) return;
    core.tick();
    std::deque<Impl::Operation> operations,deferred;
    {
        std::lock_guard lock(core.requests);
        operations.swap(core.operations);
    }
    for (auto& op : operations) {
        auto& id=op.id;
        bool dispose=op.kind==Impl::Operation::Dispose;
        if (!dispose && (core.transitions.contains(id) || core.updating.contains(id) || core.stopping_rows.contains(id))) {
            deferred.push_back(std::move(op));
            continue;
        }
        try {
            auto row=core.rows.find(id);
            if (dispose) {
                core.resolve(id,"plugin cancelled");
                auto before=core.errors.size();
                if (row!=core.rows.end()) {
                    core.invalidate({id});
                    core.edges.detach(row->second.spec);
                    core.rows.erase(row);
                }
                for (size_t i=before;i<core.errors.size();++i) {
                    if (!core.errors[i].starts_with(id+": cleanup failed: ")) continue;
                    if (!op.result->error.empty()) op.result->error+='\n';
                    op.result->error+=core.errors[i];
                }
                if (core.stopping_rows.contains(id)) {
                    core.pending_disposals[id]=op.result;
                    continue;
                }
            } else if (row==core.rows.end()) throw std::runtime_error("unknown plugin: "+id);
            else if (op.kind==Impl::Operation::Update) {
                auto& current=row->second;
                if (current.spec.config==op.config) { op.result->done=true; continue; }
                if (current.life && current.life->starting) {
                    deferred.push_back(std::move(op));
                    continue;
                }
                auto spec=current.spec;
                spec.config=std::move(op.config);
                validate(spec);
                core.begin_update(std::move(spec),op.result);
                continue;
            } else {
                core.transitions[id]=op.result;
                core.invalidate({id});
                row->second.diag.state=State::waiting;
                continue;
            }
        } catch (...) {
            op.result->error=reason();
            core.errors.push_back(id+": "+op.result->error);
            core.transitions.erase(id);
        }
        std::lock_guard lock(core.requests);
        op.result->done=true;
        if (dispose) core.disposing.erase(id);
    }
    if (!deferred.empty()) {
        std::lock_guard lock(core.requests);
        while (!deferred.empty()) {
            core.operations.push_front(std::move(deferred.back()));
            deferred.pop_back();
        }
    }
    core.settle();
}
void Core::settle() {
    // Compatibility barrier for short callbacks. A blocked operation is left
    // pending. Hosts that drive their own event loop call poll() directly.
    size_t turns;
    {
        std::lock_guard lock(impl_->requests);
        turns=std::max(size_t(1),impl_->operations.size());
    }
    while (turns--) {
        poll();
        Impl::Guard guard(*impl_,true);
        impl_->drain(Impl::Millis(500));
        if (impl_->active) break;
        std::lock_guard lock(impl_->requests);
        if (impl_->operations.empty()) break;
    }
}
uint64_t Core::rows_checked() const { return impl_->checked; }
void Core::retry(const std::string& id) {
    Impl::Guard guard(*impl_);
    auto& row = impl_->rows.at(id);
    impl_->invalidate({id});
    row.diag.state = State::waiting;
    impl_->settle();
}
void Core::fail(const std::string& id, std::string message) {
    Impl::Guard guard(*impl_);
    auto& row = impl_->rows.at(id);
    impl_->invalidate({id});
    row.diag.error = std::move(message);
    row.failed_at=impl_->serial;
    impl_->publish(row,State::failed);
    impl_->settle();
}
void Core::shutdown(std::chrono::milliseconds budget) {
    if (budget.count()<0) throw std::invalid_argument("negative shutdown budget");
    auto& core=*impl_;
    Impl::Guard guard(core);
    core.stop_deadline=Impl::Clock::now()+budget;
    request_stop();
    while (!core.updating.empty()) core.discard(core.updating.begin()->second,"core shut down");
    while (!core.started.empty()) core.stop(core.rows.at(core.started.rbegin()->second));
    core.rows.clear();
    core.edges=Dependencies(true);
    core.queue.clear();
    core.queued.clear();
    core.drain(std::max(Impl::Millis(0),std::chrono::duration_cast<Impl::Millis>(core.stop_deadline-Impl::Clock::now())));
    // Close the old mailbox before releasing graph storage. Workers that
    // ignore cancellation can only finish their own detached generation.
    for (;;) {
        for (auto& [gen,life] : core.retiring_jobs) life->holds=life->children+1;
        if (core.mailbox->close()) break;
        core.mailbox->pump(Impl::Millis(0));
    }
    core.mailbox=std::make_shared<Mailbox>();
    for (auto& [gen,life] : core.retiring_jobs) {
        life->alive=false;
        life->jobs.clear();
        if (!life->busy) core.workers->submit([life]{life->abandon();});
        const char* step=life->cleaning ? "cleanup" : (life->children ? "dependents" : life->starting ? "apply" : "native work");
        core.errors.push_back(life->spec.id+": native shutdown timed out during "+step+life->location());
    }
    core.stop_deadline=Impl::Clock::time_point::max();
    core.deadlines.clear();
    core.retiring_jobs.clear();
    core.stopping_rows.clear();
    core.active=0;
    while (!core.transitions.empty()) core.resolve(core.transitions.begin()->first,"core shut down");
    {
        std::lock_guard lock(core.requests);
        for (auto& op : core.operations) {
            op.result->error="core shut down";
            op.result->done=true;
        }
        for (auto& [id,result] : core.disposing) {
            result->error="core shut down";
            result->done=true;
        }
        core.operations.clear();
        core.disposing.clear();
        core.pending_disposals.clear();
        core.running.clear();
        core.stopping=false;
    }
}
Json Core::Call::get() const {
    if (!done.load()) throw std::logic_error("call pending");
    if (exception) std::rethrow_exception(exception);
    return value;
}
void Core::wait_for_work(std::chrono::milliseconds timeout) {
    if (!impl_->queue.empty() || timeout.count()<=0) return;
    for (auto& weak : impl_->deadlines) if (auto call=weak.lock();call && !call->done.load())
        timeout=std::min(timeout,std::max(Impl::Millis(0),std::chrono::duration_cast<Impl::Millis>(call->deadline-Impl::Clock::now())));
    auto now=Impl::Clock::now();
    for (auto& [id,timer] : impl_->timers) {
        if (!timer.owner.active() || timer.owner.lock()->starting || timer.owner.cancelled()) continue;
        if (timer.due<=now) return;
        timeout=std::min(timeout,std::chrono::ceil<Impl::Millis>(timer.due-now));
    }
    impl_->mailbox->wait_for_work(timeout);
}
void Core::set_native_pump(Cleanup fn) { impl_->pump=std::move(fn); }
void Core::set_call_timeout(std::chrono::milliseconds timeout) {
    if (timeout.count()<0) throw std::invalid_argument("negative call timeout");
    impl_->call_timeout=timeout;
}
std::shared_ptr<const Core::Call> Core::call_async(const std::string& name,const std::string& method,
                                                   const Json& args) const {
    valid(name);
    return impl_->dispatch(name,method,args,impl_->service_lookup(name,0),{},true);
}
Json Core::call(const std::string& name, const std::string& method, const Json& args) const {
    valid(name);
    return impl_->call_sync(name, method, args);
}
std::shared_ptr<const Core::Call> Core::start_bound(Context ctx,const std::string& owner,const std::string& name,
                                                     const std::string& method,const Json& args) const {
    auto caller=ctx.lock();
    if (!caller->alive || caller->core!=impl_.get()) throw std::runtime_error("plugin context expired");
    auto target=impl_->binding(*caller,name);
    if (!target || target->owner!=owner || !target->service->start ||
        !target->service->methods.contains(method) || target->service->methods.at(method)!="async") return {};
    return impl_->dispatch(name,method,args,target,caller,true);
}
bool Core::has_scoped(const std::string& name,const std::string& label) const {
    return impl_->services.contains(name+'\0'+label);
}
Json Core::call_scoped(const std::string& name, const std::string& label,
                       const std::string& method, const Json& args) const {
    valid(name);
    valid(label);
    return impl_->call_sync(name + '\0' + label, method, args);
}
Json Core::resources() const {
    auto& c=*impl_;
    size_t queued=0,calls=0;
    for (auto& [id,row] : c.rows) if (row.life) {
        queued+=row.life->jobs.size();
        calls+=row.life->calls.size();
    }
    return {{"rows",c.rows.size()},{"active",c.active},{"queued",queued},{"calls",calls},
            {"timers",c.timers.size()},{"retiring",c.retiring_jobs.size()},{"providers",c.services.size()},
            {"candidates",c.candidates.size()},{"transitions",c.transitions.size()},
            {"pending_disposals",c.pending_disposals.size()},{"deadline_capacity",c.deadlines.capacity()}};
}
Json Core::inspect() const {
    Json graph=Json::object();
    for (auto& [id,row] : impl_->rows) {
        auto& p=row.spec;
        Json info={{"requires",p.inject},{"optional",p.optional},{"isolate",p.isolate},
                   {"generation",row.diag.generation},{"state_version",p.state_version},
                   {"missing",row.diag.missing},{"error",row.diag.error}};
        auto life=row.life;
        if (life) {
            Json methods=Json::object(),bindings=Json::object(),provided=Json::object();
            for (auto& [method,n] : life->methods) methods[method]=n;
            for (auto& [key,generation] : life->bindings) {
                auto bound=impl_->binding(*life,key);
                if (bound) bindings[key]={{"owner",bound->owner},{"generation",generation}};
            }
            for (auto& key : life->exports) {
                auto it=impl_->services.find(key);
                if (it!=impl_->services.end()) provided[key.substr(0,key.find('\0'))]=it->second.service->methods;
            }
            info["bindings"]=bindings;
            info["provides"]=provided;
            info["calls"]=methods;
            info["resources"]={{"timers",life->timers.size()},{"cleanups",life->effects.size()},
                               {"listeners",life->unsubscribe.size()},{"in_flight",life->calls.size()},
                               {"busy",life->busy},{"queued",life->jobs.size()}};
        }
        graph[id]=std::move(info);
    }
    return graph;
}
std::map<std::string, Diagnostic> Core::diagnostics() const {
    std::map<std::string, Diagnostic> result;
    for (auto& [id, row] : impl_->rows) result[id] = row.diag;
    return result;
}
uint64_t Core::publication_epoch() const {return impl_->publication_epoch;}
std::map<std::string,Core::Publication> Core::publications(bool scoped) const {
    std::map<std::string,Publication> result;
    for (auto& [name,entry] : impl_->services) if (scoped || name.find('\0')==name.npos)
        result.emplace(name,Publication{entry.owner,entry.generation,entry.service->methods});
    return result;
}
Json Core::call_generation(const std::string& name,uint64_t generation,const std::string& method,const Json& args,
                           std::shared_ptr<const Caller> peer) const {
    if (!generation) throw std::invalid_argument("missing provider generation");
    return impl_->call_sync(name,method,args,generation,std::move(peer));
}
std::map<std::string, std::string> Core::providers() const {
    std::map<std::string, std::string> result;
    for (auto& [name, entry] : impl_->services) result[name] = entry.owner;
    return result;
}
std::vector<std::string> Core::take_errors() { return std::exchange(impl_->errors, {}); }
} // namespace rutis
