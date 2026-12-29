#include "dependencies.hpp"
#include "reload.hpp"
#include "native.hpp"
#include <deque>
#include <mutex>

#include <algorithm>
#include <utility>

namespace rutis {
namespace {
using namespace detail;
bool same(const Plugin& a, const Plugin& b) {
#ifdef RUTIS_FTLC_FIBERS
    if (a.native_cpu_percent!=b.native_cpu_percent) return false;
#ifndef RUTIS_FTLC_AUTO
    if (a.native_migratable!=b.native_migratable) return false;
#endif
#endif
    return a.state_family==b.state_family && a.state_version==b.state_version && a.host_adapter==b.host_adapter && a.revision == b.revision && a.config == b.config && a.inject == b.inject &&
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

struct Context::Lifetime {
    Core::Impl* core = nullptr; // only dereferenced on the owner through mailbox
    std::shared_ptr<Mailbox> mailbox;
    Plugin spec;
    uint64_t generation = 0;
    std::vector<Disposer> effects;
    std::vector<Cleanup> unsubscribe;
    Json saved;
    uint64_t previous=0;
    std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    std::map<uint64_t,Disposer> timers;
    std::map<std::string, uint64_t> bindings;
    Names exports;
    std::map<std::string,uint64_t> methods;
    std::map<std::string,std::shared_ptr<Service>> staged;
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
        while (!effects.empty()) {
            auto item=std::move(effects.back());
            effects.pop_back();
            try { item.dispose(); }
            catch (...) { failures.push_back(spec.id + ": cleanup failed: " + reason()); }
        }
    }
};

struct Core::Impl {
    struct Row {
        Plugin spec;
        Diagnostic diag;
        std::shared_ptr<Context::Lifetime> life;
        Json saved = nullptr;
        uint64_t previous = 0;
    };
    using Life = Context::Lifetime;
    using Instance = std::shared_ptr<Life>;
    using Entry = Life::Entry;
    std::shared_ptr<Mailbox> mailbox=std::make_shared<Mailbox>();
    std::shared_ptr<Executor> workers;
    Subscribe subscribe;
    Dispatch events;
    explicit Impl(std::shared_ptr<Executor> executor)
        : workers(executor ? std::move(executor) : std::make_shared<Workers>()) {}
    std::map<uint64_t,Instance> retiring_jobs;
    std::map<std::string,size_t> stopping_rows;
    size_t active=0, completed=0;
    std::chrono::milliseconds call_timeout{1000};
    Cleanup pump,turn;
    using Clock = std::chrono::steady_clock;
    using Millis = std::chrono::milliseconds;

    void run(const Instance& life) {
        if (life->busy || life->jobs.empty()) return;
        auto task=std::make_shared<Life::Job>(std::move(life->jobs.front()));
        life->jobs.pop_front();
        life->busy=true;
        ++active;
        auto execute=[life,task]() mutable {
            auto& job=*task;
            std::exception_ptr error;
#ifdef RUTIS_FTLC_FIBERS
            // Retiring jobs have a cancelled token by construction. Let their
            // disposers run normally even in unwind-enabled plugin code.
            fiber_configure(life->closing.load() ? nullptr : life->cancelled.get(),&life->spec);
#endif
            try { job.work(); } catch (...) { error=std::current_exception(); }
#ifdef RUTIS_FTLC_FIBERS
            fiber_configure(nullptr,nullptr);
#endif
            job.work={};
            if (!life->mailbox->post([life,finish=std::move(job.finish),error] {
                auto& core=*life->core;
                --core.active;
                life->busy=false;
                finish(error);
                core.run(life);
                core.try_cleanup(life);
            })) life->abandon();
        };
        try { workers->submit(std::move(execute)); }
        catch (...) {
            // A rejecting executor has not acquired the job. Complete it
            // through the owner mailbox just like a worker-side exception.
            auto error=std::current_exception();
            mailbox->post([life,task,error]{
                auto& core=*life->core;
                --core.active;
                life->busy=false;
                task->finish(error);
                core.run(life);
                core.try_cleanup(life);
            });
        }
    }
    void enqueue(const Instance& life,Cleanup work,std::function<void(std::exception_ptr)> finish) {
        life->jobs.push_back({std::move(work),std::move(finish)});
        run(life);
    }
    // Drain a snapshot of ready messages. In particular an interval or a
    // constantly posting worker cannot keep the loop in this turn forever.
    void ready() {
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
#ifdef RUTIS_RESIDENT
    std::function<std::string(const char*)> unavailable;
#endif
    std::map<std::string, Row> rows;
    using Services = std::map<std::string, Entry>;
    Services services;
    const Services* retiring = nullptr;
    Dependencies edges;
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
#ifdef RUTIS_FTLC_AUTO
        if (kind!=Operation::Update) fiber_io_wake();
#endif
        if (operations.empty()) mailbox->post([]{});
        operations.push_back({std::move(id),kind,std::move(value),result});
        return result;
    }
    struct Timer {
        Context owner;
        Clock::time_point due;
        std::chrono::milliseconds delay;
        Cleanup callback;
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
                if (auto item=timers.find(id); item!=timers.end()) item->second.due=Clock::now()+delay;
            };
            auto work=[life,fn=std::move(timer.callback)] {
                if (!life->cancelled->load()) fn();
            };
            if (!life->spec.host_adapter) enqueue(life,std::move(work),finish);
            else {
                try { work(); } catch (...) { finish(std::current_exception()); continue; }
                finish({});
            }
        }
    }
    std::map<std::string,Diagnostic>* journal = nullptr;
    uint64_t serial = 0, checked = 0;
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
    const Entry* binding(const Life& life,const std::string& name) const {
        auto bound=life.bindings.find(name);
        if (bound==life.bindings.end()) return nullptr;
        if (auto it=life.retained.find(name);it!=life.retained.end()) return &it->second;
        return lookup(key(life.spec,name),bound->second,life.parked);
    }
    static void complete(const std::shared_ptr<Call>& result,std::exception_ptr error) {
        if (result->done.load()) return;
        result->exception=error;
        if (error) result->error=describe(error);
        result->done=true;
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
            if (result->done.load()) return;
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
        });
    }
    void route(const std::string& name,const std::string& method,const Json& args,const Entry* entry,
               const Instance& caller,const std::shared_ptr<Call>& result,bool async) {
        auto service=entry->service;
        if (!service->methods.contains(method))
            throw std::runtime_error(name.substr(0,name.find('\0'))+" has no method "+method);
        if (!args.is_array()) throw std::invalid_argument("arguments must be an array");
        auto life=entry->provider.lock();
        if (!life || !life->alive || life->cleaning) throw std::runtime_error("plugin context expired");
        ++life->methods[name.substr(0,name.find('\0'))+"."+method];
        if (invoking.size()>=64) throw std::runtime_error("call chain too deep");
        if (life->spec.host_adapter) {
            if (async && service->start) {
                std::weak_ptr<Life> weak=life;
                life->calls.insert(result);
                AsyncSink sink{[result]{return result->done.load();},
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
#ifdef RUTIS_RESIDENT
            if (unavailable) throw std::runtime_error(message+unavailable(suffix));
#endif
            throw std::runtime_error(message+suffix);
        }
        route(name,method,args,entry,caller,result,async);
    }
    std::shared_ptr<Call> dispatch(const std::string& name,const std::string& method,const Json& args,
                                    const Entry* entry,const Instance& caller={},bool async=false) {
        auto result=std::make_shared<Call>();
        try { call(name,method,args,entry,caller,result,async); }
        catch (...) { complete(result,std::current_exception()); }
        return result;
    }
    Json wait(const std::shared_ptr<Call>& result) {
        auto deadline=Clock::now()+call_timeout;
        while (!result->done.load()) {
            if (call_timeout.count() && Clock::now()>=deadline) {
                complete(result,std::make_exception_ptr(std::runtime_error("native call timed out")));
                break;
            }
            mailbox->pump(Millis(1));
            if (!changing && !result->done.load()) {
                if (pump) pump();
                if (invoking.empty()) turn();
            }
        }
        return result->get();
    }
    Json call_sync(const std::string& name,const std::string& method,const Json& args,uint64_t expected=0) {
        return wait(dispatch(name,method,args,lookup(name,expected,false)));
    }
    void publish(Row& row,State state) {
        row.diag.state=state;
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
        auto cleanup=[life] {
            life->cleanup();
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
        for (auto& off : life->unsubscribe) off();
        life->unsubscribe.clear();
        life->cancelled->store(true);
#ifdef RUTIS_FTLC_AUTO
        fiber_io_wake();
#endif
#ifdef RUTIS_FTLC_FIBERS
        fiber_wake();
#endif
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
                    if (rows.at(user).life && dirty.insert(user).second) todo.push_back(user);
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
                auto it=services.find(key(current.spec,name));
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
                if (!draft->ids.contains(user)) continue;
                auto old=services.find(k);
                if (old==services.end() || !draft->ids.contains(old->second.owner)) continue;
                if (!--draft->missing.at(user)) start(candidates.at(user),true);
            }
        }
        for (auto& k : rows.at(id).life->exports) {
            if (life->staged.contains(k)) continue;
            for (auto& user : edges.users(k)) if (draft->ids.contains(user)) {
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
        bool lost=false;
        for (auto& name : spec.inject)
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
        auto& spec=row.spec;
        row.diag={State::starting,{},{},++serial};
        auto life=std::make_shared<Life>();
        life->core=this;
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
                auto k=key(spec,name);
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
        auto work=[life,check_only] {
            auto& p=life->spec;
            if (!p.host_adapter && p.validate_config) p.validate_config(p.config);
            if (check_only) return;
            life->validated=true;
            if (!p.host_adapter && p.observe) {
                try { p.observe({State::starting,{},{},life->generation}); }
                catch (...) { life->failures.push_back(p.id+": observer failed: "+reason()); }
            }
            if (!life->cancelled->load()) p.apply(Context(life),p.config);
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
            if (row.life) {
                for (auto& name : row.spec.inject) {
                    auto provider = services.find(key(row.spec,name));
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
                for (auto& name : row.spec.inject)
                    if (!services.contains(key(row.spec,name))) missing.insert(name);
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
                (old.life->busy || !old.life->jobs.empty()))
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
            journal = &previous;
            retiring = &old_services;
        }
        struct Reset {
            Impl& core;
            ~Reset() { core.retiring=nullptr; core.journal=nullptr; }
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
                auto deadline=Clock::now()+Millis(1000);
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
                if (row.diag.state==State::failed && (added.contains(id) || previous.contains(id)))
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
            throw;
        }
        retire(parked,dirty);
    }
};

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
        result=Disposer([weak=life_,id] {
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
        core.timers.emplace(id,Core::Impl::Timer{*this,Core::Impl::Clock::now()+delay,delay,std::move(callback),repeat});
    });
    return result;
}
Disposer Context::timeout(std::chrono::milliseconds delay,Cleanup callback) const {
    return timer(delay,std::move(callback),false);
}
Disposer Context::interval(std::chrono::milliseconds period,Cleanup callback) const {
    return timer(period,std::move(callback),true);
}
Cancellation Context::cancellation() const { return Cancellation(lock()->cancelled); }
bool Context::cancelled() const {
    auto life=life_.lock();
    return !life || life->cancelled->load();
}
Disposer Context::effect(Cleanup cleanup) const {
    auto life=lock();
    Disposer result;
    life->mailbox->sync([&] {
        if (!active() || !cleanup) throw std::logic_error("cannot register cleanup");
        result=Disposer(std::move(cleanup));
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
void Context::on(const std::string& name,EventHandler fn) const {
    on_route(name,[fn=std::move(fn)](const Json& args,const EventNext&){return fn(args);});
}
void Context::on_route(const std::string& name,EventRoute fn) const {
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
        life->unsubscribe.push_back(core.subscribe(*this,name,std::move(deliver)));
    });
}
Json Context::dispatch(const std::string& name,const std::string& mode,const Json& args) const {
    auto life=lock();
    Json result;
    life->mailbox->sync([&]{
        if (!active() || !life->core->events) throw std::runtime_error("event bus unavailable");
        result=life->core->events(name,mode,args);
    });
    return result;
}
void Core::set_events(Subscribe on,Dispatch dispatch) {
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
    auto k=key(life->spec,name);
    life->mailbox->sync([&] {
        if (!active() || cancelled()) throw std::logic_error("cannot provide "+name);
        auto& core=*life->core;
        auto item=std::make_shared<Service>(std::move(service));
        if (life->starting && !life->spec.host_adapter) {
            if (!life->staged.emplace(k,std::move(item)).second)
                throw std::runtime_error(name+" is already provided by "+id());
            return;
        }
        if (auto old=core.services.find(k);old!=core.services.end())
            throw std::runtime_error(name+" is already provided by "+old->second.owner);
        core.install(life,k,std::move(item));
    });
}
void Context::withdraw(const std::string& name) const {
    valid(name);
    auto life=lock();
    life->mailbox->sync([&] {
        if (!active()) return;
        auto k=key(life->spec,name);
        life->staged.erase(k);
        life->core->remove(*life,k);
    });
}
bool Context::active() const {
    auto life=life_.lock();
    return life && life->alive && !life->parked && !life->closing;
}
bool Context::has(const std::string& name) const {
    auto life=lock();
    bool result=false;
    life->mailbox->sync([&] { result=life->alive && life->core->binding(*life,name); });
    return result;
}
Json Context::methods(const std::string& name) const {
    auto life=lock();
    Json result;
    life->mailbox->sync([&] {
        auto entry=life->alive ? life->core->binding(*life,name) : nullptr;
        if (!entry) throw std::runtime_error("unavailable binding: "+name);
        result=entry->service->methods;
    });
    return result;
}
Json Context::call(const std::string& name,const std::string& method,const Json& args) const {
    auto life=lock();
    std::shared_ptr<Core::Call> result;
    std::chrono::milliseconds timeout{};
    life->mailbox->sync([&] {
        if (!life->alive) throw std::runtime_error("plugin context expired");
        if (!life->bindings.contains(name)) throw std::runtime_error("unbound service: "+name);
        auto& core=*life->core;
        timeout=core.call_timeout;
        result=core.dispatch(name,method,args,core.binding(*life,name),life);
    });
    if (life->mailbox->local()) return life->core->wait(result);
    if (!life->mailbox->await(result->done,timeout)) {
        life->mailbox->sync([&] {
            Core::Impl::complete(result,std::make_exception_ptr(std::runtime_error("native call timed out")));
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
#ifdef RUTIS_RESIDENT
void Core::set_unavailable_suffix(std::function<std::string(const char*)> format) {
    impl_->unavailable = std::move(format);
}
#endif
void Core::reconcile(std::vector<Plugin> desired) {
    reconcile_async(std::move(desired));
    Impl::Guard guard(*impl_,true);
    impl_->drain(Impl::Millis(50));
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
#ifdef RUTIS_FTLC_AUTO
    detail::fiber_io_wake();
#endif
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
        impl_->drain(Impl::Millis(40));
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
    impl_->publish(row,State::failed);
    impl_->settle();
}
void Core::shutdown() {
    auto& core=*impl_;
    Impl::Guard guard(core);
    request_stop();
    while (!core.updating.empty()) core.discard(core.updating.begin()->second,"core shut down");
    while (!core.started.empty()) core.stop(core.rows.at(core.started.rbegin()->second));
    core.rows.clear();
    core.edges={};
    core.queue.clear();
    core.queued.clear();
    core.drain(Impl::Millis(100));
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
        core.errors.push_back(life->spec.id+": native shutdown timed out");
    }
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
    auto now=Impl::Clock::now();
    for (auto& [id,timer] : impl_->timers) {
        if (!timer.owner.active() || timer.owner.lock()->starting || timer.owner.cancelled()) continue;
        if (timer.due<=now) return;
        timeout=std::min(timeout,std::chrono::ceil<Impl::Millis>(timer.due-now));
    }
    impl_->mailbox->wait_for_work(timeout);
}
void Core::set_native_pump(Cleanup fn) { impl_->pump=std::move(fn); }
void Core::set_native_timeout(std::chrono::milliseconds timeout) { impl_->call_timeout=timeout; }
std::shared_ptr<const Core::Call> Core::call_async(const std::string& name,const std::string& method,
                                                   const Json& args) const {
    valid(name);
    return impl_->dispatch(name,method,args,impl_->lookup(name,0,false),{},true);
}
Json Core::call(const std::string& name, const std::string& method, const Json& args) const {
    valid(name);
    return impl_->call_sync(name, method, args);
}
Json Core::call_scoped(const std::string& name, const std::string& label,
                       const std::string& method, const Json& args) const {
    valid(name);
    valid(label);
    return impl_->call_sync(name + '\0' + label, method, args);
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
std::map<std::string,Core::Publication> Core::publications() const {
    std::map<std::string,Publication> result;
    for (auto& [name,entry] : impl_->services) if (name.find('\0')==name.npos)
        result.emplace(name,Publication{entry.owner,entry.generation,entry.service->methods});
    return result;
}
Json Core::call_generation(const std::string& name,uint64_t generation,const std::string& method,const Json& args) const {
    if (!generation) throw std::invalid_argument("missing provider generation");
    return impl_->call_sync(name,method,args,generation);
}
std::map<std::string, std::string> Core::providers() const {
    std::map<std::string, std::string> result;
    for (auto& [name, entry] : impl_->services) result[name] = entry.owner;
    return result;
}
std::vector<std::string> Core::take_errors() { return std::exchange(impl_->errors, {}); }
} // namespace rutis
