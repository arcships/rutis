#include "loader.hpp"
#include "paths.hpp"
#include "native.hpp"
#include "reload.hpp"
#include <algorithm>
#include <iostream>

namespace rutis {
namespace detail {
std::string state(State s) {
    switch (s) {
        case State::waiting: return "waiting for its services";
        case State::starting: return "starting";
        case State::running: return "running";
        case State::stopping: return "stopping";
        case State::failed: return "failed";
        case State::disposed: return "stopped";
    }
    throw std::logic_error("invalid row state");
}
// Keep the most recent unresolved attempt per live source, plus the project
// read. Repairing one file must not hide another file still serving old code.
void ProjectState::retire_failures(const Names& refreshed, bool project_read) {
    for (auto& report : reload_failures) {
        auto& versions=report.at("active_versions").items();
        std::erase_if(versions,[&](const auto& item) {
            auto it=current.sources.find(item.first);
            return refreshed.contains(item.first) || it==current.sources.end() ||
                   Json(it->second.runtime->version)!=item.second;
        });
    }
    std::erase_if(reload_failures,[&](const Json& report) {
        return report.at("refresh").empty() ? project_read : report.at("active_versions").empty();
    });
}
void ProjectState::reload_status(Json& status) const {
    if (!reload_failures.empty()) status["last_reload"]=reload_failures.back();
    if (reload_failures.size()>1) {
        Json failures=Json::array();
        for (auto& item : reload_failures) failures.push_back(item);
        status["reload_failures"]=std::move(failures);
    }
}
} // namespace detail
Host::Impl::Impl(std::vector<Plugin> plugins, RuntimeRegistry adapters,std::shared_ptr<Executor> executor)
    : native(std::move(plugins)), registry(std::move(adapters)), core(std::move(executor)) {
    core.set_events([this](Context ctx,const std::string& name,EventRoute fn,ListenerOptions options,SourceSite where){
        return bus.subscribe(ctx,name,std::move(fn),options,++serial,recorder?recorder->site(where):0);
    },[this](const std::string& name,const std::string& mode,const Json& args){
        if (name.starts_with("rutis/")) throw std::runtime_error("reserved event: "+name);
        return event(nullptr,{{"row","native"},{"mode",mode},{"name",name},{"args",args}});
    },[this](const std::string& id,const Diagnostic& d) {
        if (bus.closing || id==builtin || bus.listeners.empty()) return;
        auto* plan=project_state.staging && d.state!=State::stopping ? project_state.staging : &project_state.current;
        auto pos=plan->placements.find(id);
        const char* state=d.state==State::running ? "running" : d.state==State::stopping ? "stopped"
                          : d.state==State::failed ? "failed" : "pending";
        auto item=pos==plan->placements.end() ? Desired::Placement{id,"native:"+id,Json::array()} : pos->second;
        bus.changes.push_back({serial,Json{{"row",item.row},{"plugin",item.plugin},{"scope",item.scope},{"state",state},
                               {"generation",d.generation},{"phase",detail::state(d.state)},
                               {"error",d.error.empty()?Json(nullptr):Json(d.error)}}});
    });
    Json shape = {{"status","async"},{"create","async"},{"remove","async"},{"reload","async"}};
    for (auto method : {"update","set_disabled","set_isolate","set_inject","move_to",
                        "rename_module","create_instance","close_instance","batch"}) shape[method]="async";
    Json sessions={{"open","sync"}};
    native.insert(native.begin(),Plugin{builtin,"1",{},[this,shape,sessions](Context ctx,const Json&) {
        root=std::make_shared<Context>(ctx);
        ctx.provide("rutis/sessions",{sessions,[](auto&,auto&) -> Json {
            throw std::runtime_error("declare rutis/sessions in inject or use Host::open_channel");
        }});
        ctx.provide("rutis/loader",{shape,[this](auto& method,auto& args) {
            return manage(method,args);
        }});
    },Json::object(),{},{},{{"rutis/loader",shape},{"rutis/sessions",sessions}}});
    native.front().host_adapter=true;
    core.set_native_pump([this]{pump(Millis(0));});
}

Json Host::Impl::shutdown(Millis budget) {
    if (budget.count()<0) throw std::invalid_argument("negative shutdown budget");
    auto until=Clock::now()+budget;
    for (auto& error : core.take_errors()) std::cerr << error << '\n';
    for (auto& [key,peer] : wire_state.sessions) {
        peer.session->stop_by(until);
        if (peer.link.process) peer.link.process->stop_by(until);
    }
    project_state.changing=true;
    bus.closing=true;
    wire_state.deferred.clear();
    wire_state.refs.stopping.store(false);
    nodes.dialing.clear();
    nodes.accepting.clear();
    core.shutdown(std::max(Millis(0),std::chrono::duration_cast<Millis>(until-Clock::now())));
    auto faults=core.take_errors();
    // A mounted custom peer speaks the same dispose protocol as a child.
    // Its transport must remain usable until it acknowledges or times out.
    for (auto& [session,link] : nodes.links) if (link.config.custom) {
        try { session->dispose(); }
        catch (const std::exception& e) { faults.push_back(e.what()); }
    }
    close_channels();
    while (!nodes.links.empty()) detach(nodes.links.begin()->first);
    nodes.retry.clear();
    nodes.revoked.clear();
    nodes.remote_dirty=false;
    // Close every channel first, so a stuck runtime cannot consume the
    // entire grace period while the other runtimes still await EOF.
    std::vector<std::unique_ptr<ChildProcess>> children;
    for (auto& [id,peer] : wire_state.sessions)
        if (peer.link.process) children.push_back(std::move(peer.link.process));
    root.reset();
    registered.clear();
    project_state.clear();
    bus.clear();
    wire_state.sweep_releases({},[](Session*){return false;},&faults);
    for (auto& child : children)
        if (!child->finish()) faults.push_back("forced process exit: "+std::to_string(child->pid()));
    wire_state.live.clear();
    wire_state.slots.clear();
    wire_state.leases.clear();
    wire_state.publications.clear();
    wire_state.failures.clear();
    project_state.changing=false;
    Json outstanding=Json::array();
    std::string why;
    for (const auto& error : faults) {
        if (!why.empty()) why+='\n';
        why+=error;
        auto split=error.find(": native shutdown timed out during ");
        if (split!=error.npos) outstanding.push_back(error.substr(0,split));
    }
    return {{"clean",faults.empty()},{"unfinished",faults.empty()?Json(nullptr):Json(why)},
            {"stillRunning",outstanding},{"waiting",outstanding.size()}};
}

Host::Host(std::vector<Plugin> native, RuntimeRegistry registry,std::shared_ptr<Executor> executor)
    : impl_(std::make_unique<Impl>(std::move(native),std::move(registry),std::move(executor))) {}
Host::~Host() { shutdown(); }
void Host::request_stop() {
    impl_->wire_state.refs.stopping.store(true);
    impl_->core.request_stop();
}
Json Host::shutdown_report(Millis budget) { return impl_->shutdown(budget); }
void Host::shutdown(Millis budget) {
    auto result=shutdown_report(budget);
    if (result.at("clean")==false) std::cerr << result.at("unfinished").text() << '\n';
}
Json Host::check(const fs::path& file,bool strict) {
    // The probe owns its own sessions, references and protocol dispatcher.
    // No apply runs, including native constructors and the loader service.
    Host probe({impl_->native.begin()+1,impl_->native.end()},impl_->registry);
    probe.impl_->project_state.policy=impl_->project_state.policy;
    probe.impl_->project_state.imports=impl_->project_state.imports;
    probe.impl_->project_state.import_names=impl_->project_state.import_names;
    probe.impl_->project_state.local_services = impl_->project_state.local_services;
    probe.impl_->project_state.layers = impl_->project_state.layers;
    probe.impl_->project_state.evaluator = impl_->project_state.evaluator;
    probe.impl_->project_state.instances = impl_->project_state.instances;
    probe.impl_->nodes.reserved=impl_->nodes.reserved;
    probe.impl_->nodes.npm_default=impl_->nodes.npm_default;
    probe.impl_->checking=true;
    check_native(probe.impl_->native);
    auto plan = probe.impl_->prepare(file,{},read(file,impl_->registry),strict,strict);
    for (auto& row : plan.report) {
        row.erase("entry");
        row.erase("schema");
    }
    return plan.report;
}
std::map<fs::path,Names> Host::sources() const {
    std::map<fs::path,Names> paths;
    for (auto& [id,source] : impl_->project_state.current.sources)
        for (auto& path : source.files) paths[path].insert(id);
    return paths;
}
void Host::set_call_timeout(Millis limit) {
    if (limit.count()<0) throw std::invalid_argument("negative call timeout");
    impl_->wire_state.call_timeout=limit;
    impl_->core.set_call_timeout(limit);
    for (auto& [id,peer] : impl_->wire_state.sessions) peer.session->set_timeout(limit);
}
void Host::set_runtime_policy(RuntimePolicy policy) {
    if (!impl_->project_state.current.file.empty()) throw std::logic_error("set runtime policy before load");
    if (policy.greeting.count()<0 || policy.max_message<512 || policy.max_message>256ull*1024*1024)
        throw std::invalid_argument("invalid runtime greeting or max_message");
    impl_->project_state.policy=std::move(policy);
}
void Host::set_import_policy(Publication mode,Names names) {
    if (!impl_->project_state.current.file.empty()) throw std::logic_error("set import policy before load");
    impl_->project_state.imports=mode;
    impl_->project_state.import_names=std::move(names);
}
void Host::local_service(std::string name) {
    if (!impl_->project_state.current.file.empty() || name.empty()) throw std::logic_error("register local services before load");
    impl_->project_state.local_services.insert(std::move(name));
}
void Host::load_layers(const std::vector<fs::path>& layers, const fs::path& file) {
    auto previous = impl_->project_state.layers;
    impl_->project_state.layers = layers;
    try { load(file); } catch (...) { impl_->project_state.layers = std::move(previous); throw; }
}
void Host::set_evaluator(Evaluator evaluator) {
    if (!impl_->project_state.current.file.empty()) throw std::logic_error("register evaluator before load");
    impl_->project_state.evaluator=std::move(evaluator);
}
void Host::create_instance(std::string group, std::string id, std::string parent,Json with) {
    impl_->instance(group,id,parent,false,std::move(with));
}
void Host::close_instance(const std::string& id) { impl_->instance({},id,{},true); }
Json Host::call_instance(const std::string& id, const std::string& service,
                         const std::string& method, const Json& args) {
    auto& state=impl_->project_state;
    auto& labels=state.current.scopes.at(id);
    std::string label;
    for (auto instance=id;!instance.empty();instance=state.instances.at(instance).parent) {
        auto candidate="\3"+instance;
        if ((labels.contains(service) && labels.at(service)==candidate) ||
            impl_->core.has_scoped(service,candidate)) {
            label=std::move(candidate);
            break;
        }
    }
    if (label.empty()) return call(service,method,args);
    auto value=impl_->core.call_scoped(service,label,method,args);
    impl_->settle();
    impl_->prune(impl_->project_state.current.sessions);
    return value;
}
void Host::enable_config_edits(bool enabled) { impl_->project_state.editing=enabled; }
void Host::load(const fs::path& file, const Names& refresh) {
    load_transactional(file,refresh,{});
}
void Host::load_transactional(const fs::path& file, const Names& refresh, Cleanup before_commit) {
    if (impl_->project_state.memory) throw std::logic_error("cannot switch project storage without shutdown");
    impl_->reload(full_path(file),refresh,before_commit?"package":impl_->project_state.layers.empty()?"project":"layers",
                  [&]{return read(file,impl_->registry);},before_commit);
}
void Host::Impl::reload(const fs::path& file,const Names& refresh,const char* origin,
                        const std::function<Json()>& read_next,const Cleanup& accept) {
    std::string phase="read";
    try {
        auto next=read_next();
        update(file,refresh,next,false,accept,&phase);
        project_state.retire_failures(refresh,std::string_view(origin)!="module");
    } catch (const std::exception& e) {
        auto& project=project_state;
        if (!project.current.file.empty()) {
            std::string message=e.what();
            const char* kind=message.starts_with("RollbackFailed") ? "RollbackFailed" :
                             dynamic_cast<const detail::StateBusy*>(&e) ? "Deferred" : "ApplyFailed";
            Json versions=Json::object();
            for (auto& id : refresh) {
                auto it=project.current.sources.find(id);
                if (it!=project.current.sources.end()) versions[id]=it->second.runtime->version;
            }
            if (message.starts_with("RollbackFailed")) phase="rollback";
            project.retire_failures(refresh,refresh.empty());
            project.reload_failures.push_back(Json{{"kind",kind},{"phase",phase},{"origin",origin},{"error",message},
                {"refresh",refresh},{"retained",true},{"active_versions",std::move(versions)}});
        }
        throw;
    }
}
void Host::defer(Cleanup action) { impl_->defer(std::move(action)); }
void Host::Impl::defer(Cleanup action) {
    auto& state=wire_state;
    if (!action) throw std::invalid_argument("empty task");
    if (bus.closing || state.refs.stopping.load()) throw std::runtime_error("host closing");
    if (state.deferred.size()>=1024) throw std::runtime_error("too many deferred tasks");
    state.deferred.push_back(std::move(action));
}
void Host::poll(Millis timeout) {
    if (!impl_->wire_state.deferred.empty()) timeout=0ms;
    if (impl_->wire_state.sessions.empty() && impl_->project_state.current.ports.empty() && impl_->nodes.dialing.empty() &&
        impl_->nodes.accepting.empty() && impl_->nodes.channels.empty() && impl_->nodes.links.empty()) {
        impl_->core.wait_for_work(timeout);
        timeout=Millis(0);
    } else if (impl_->core.pending()) timeout=std::min(timeout,Millis(1));
    impl_->pump(timeout);
    impl_->network();
    impl_->supervise();
    impl_->settle();
    impl_->sync_links();
    impl_->prune(impl_->project_state.current.sessions);
}
Json Host::call(const std::string& name, const std::string& method, const Json& args) {
    auto result = impl_->core.call(name,method,args);
    impl_->settle();
    impl_->prune(impl_->project_state.current.sessions);
    return result;
}
std::shared_ptr<const Core::Call> Host::call_async(const std::string& name, const std::string& method, const Json& args) {
    return impl_->core.call_async(name,method,args);
}
Json Host::observability_snapshot() const {
    if (impl_->recorder) return impl_->recorder->snapshot();
    return {{"mode","off"},{"active_listeners",0},{"rows",Json::array()},{"samples",Json::array()}};
}
Json Host::observability_sites() const {
    return impl_->recorder?impl_->recorder->sites():Json::array();
}
Json Host::inspect() const {
    auto result=status();
    auto graph=impl_->core.inspect();
    graph.erase(builtin);
    Json modules=Json::object();
    for (auto& [id,src] : impl_->project_state.current.sources) {
        Json files=Json::array();
        for (auto& path : src.files) files.push_back(utf8(path));
        auto& rt=*src.runtime;
        modules[id]={{"entry",src.entry},{"files",files},{"version",rt.version},
                     {"backend",rt.module ? rt.module->backend : rt.command.endpoint}};
    }
    for (auto& item : impl_->project_state.current.remote)
        modules[item.id]={{"backend","remote"},{"node",item.route},{"entry",item.entry}};
    size_t pending=0,tasks=0;
    for (auto& [key,peer] : impl_->wire_state.sessions) {
        pending+=peer.session->in_flight();
        tasks+=peer.session->pending();
    }
    result["graph"]=std::move(graph);
    result["observability"]=observability_snapshot();
    result["modules"]=std::move(modules);
    Json programs=Json::object();
    for (auto& [v,rt] : impl_->project_state.current.processes) if (rt->binary) {
        programs[rt->command.endpoint]={{"state",rt->dormant?"dormant":rt->session?"running":"down"},
            {"start",rt->binary->eager?"eager":"on-demand"},{"rows",rt->rows},
            {"idle",rt->binary->eager ? Json(nullptr) : Json(rt->binary->idle.count())}};
    }
    if (!programs.empty()) result["binaries"]=std::move(programs);
    result["extensions"]=impl_->registry.extensions();
    if (!impl_->project_state.current.origins.empty()) result["origins"]=impl_->project_state.current.origins;
    auto& refs=impl_->wire_state.refs;
    result["resources"]={{"core",impl_->core.resources()},{"channels",impl_->nodes.channels.size()},{"wire_pending",tasks},
                         {"references",refs.size()},{"held_references",refs.held()},
                         {"waits",refs.waits.size()},{"wait_capacity",refs.waits.capacity()},
                         {"sessions",impl_->wire_state.sessions.size()},{"listeners",impl_->bus.listeners.size()},
                         {"wire_rows",impl_->wire_state.live.size()},{"leases",impl_->wire_state.leases.size()},
                         {"slots",impl_->wire_state.slots.size()},{"publication_sets",impl_->wire_state.publications.size()},
                         {"releases",impl_->wire_state.releases.size()},{"pending_failures",impl_->wire_state.failures.size()},
                         {"listener_capacity",impl_->bus.listeners.capacity()},{"wire_calls",pending},{"links",impl_->nodes.links.size()}};
    return result;
}
Json Host::status() const {
    Json rows = Json::object(), processes = Json::object(), services=Json::object();
    for (auto& [id,d] : impl_->core.diagnostics()) if (id!=builtin)
        rows[id] = {{"state",state(d.state)},{"missing",d.missing},{"error",d.error},{"generation",d.generation}};
    for (auto& [version,rt] : impl_->project_state.current.processes) {
        if (rt->dormant) continue;
        auto name = rt->command.endpoint;
        if (processes.contains(name)) name += "@" + std::to_string(version);
        processes[name] = rt->session ? Json(rt->pid) : Json(nullptr);
        if (!rt->session)
            for (auto& id : rt->rows) rows[id]={{"state","waiting for runtime "+name},{"error","down"}};
    }
    for (auto& [name,id] : impl_->core.providers()) services[name]=id==builtin ? "host" : id;
    for (auto& item : impl_->project_state.current.remote) if (!rows.contains(item.id))
        rows[item.id]={{"state","waiting for runtime "+item.route},{"error",""}};
    for (auto& [id,reason] : impl_->project_state.current.remote_errors)
        rows[id]={{"state","failed"},{"error",reason}};
    for (auto& [id,item] : impl_->project_state.current.placements) {
        if (item.scope.empty() || !rows.contains(id)) continue;
        rows[id]["row"]=item.row;
        rows[id]["scope"]=item.scope;
    }
    Json ports=Json::object();
    for (auto& [id,port] : impl_->project_state.current.ports) if (port) ports[id]=port->bound;
    Json result={{"rows",rows},{"services",services},{"runtimes",processes},
            {"connections",impl_->nodes.connections(impl_->project_state.current)},{"listeners",ports},
            {"instances",impl_->project_state.current.instances},{"calls",impl_->project_state.counts}};
    if (!impl_->project_state.current.warnings.empty()) result["warnings"]=impl_->project_state.current.warnings;
    impl_->project_state.reload_status(result);
    return result;
}
} // namespace rutis
