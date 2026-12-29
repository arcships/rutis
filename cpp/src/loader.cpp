#include "loader.hpp"
#include "paths.hpp"
#include "native.hpp"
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
} // namespace detail
Host::Impl::Impl(std::vector<Plugin> plugins, RuntimeRegistry adapters,std::shared_ptr<Executor> executor)
    : native(std::move(plugins)), registry(std::move(adapters)), core(std::move(executor)) {
    core.set_events([this](Context ctx,const std::string& name,EventRoute fn){
        return bus.subscribe(ctx,name,std::move(fn),++serial);
    },[this](const std::string& name,const std::string& mode,const Json& args){
        if (name.starts_with("rutis/")) throw std::runtime_error("reserved event: "+name);
        return event(nullptr,{{"row","native"},{"mode",mode},{"name",name},{"args",args}});
    });
    Json shape = {{"status","async"},{"create","async"},{"remove","async"},{"reload","async"}};
    for (auto method : {"update","set_disabled","set_isolate","set_inject","move_to",
                        "rename_module","create_instance","close_instance"}) shape[method]="async";
    native.insert(native.begin(),Plugin{builtin,"1",{},[this,shape](Context ctx,const Json&) {
        ctx.provide("rutis/loader",{shape,[this](auto& method,auto& args) {
            return manage(method,args);
        }});
    },Json::object(),{},{},{{"rutis/loader",shape}}});
    native.front().host_adapter=true;
    core.set_native_pump([this]{pump(Millis(0));});
}

void Host::Impl::shutdown() {
    project_state.changing=true;
    wire_state.refs.stopping.store(false);
    nodes.dialing.clear();
    nodes.accepting.clear();
    core.shutdown();
    while (!nodes.links.empty()) detach(nodes.links.begin()->first);
    nodes.retry.clear();
    nodes.remote_dirty=false;
    for (auto& error : core.take_errors()) std::cerr << error << '\n';
    project_state.clear();
    bus.clear();
    prune({});
    project_state.changing=false;
}

Host::Host(std::vector<Plugin> native, RuntimeRegistry registry,std::shared_ptr<Executor> executor)
    : impl_(std::make_unique<Impl>(std::move(native),std::move(registry),std::move(executor))) {}
Host::~Host() { shutdown(); }
void Host::request_stop() {
    impl_->wire_state.refs.stopping.store(true);
    impl_->core.request_stop();
}
void Host::shutdown() { impl_->shutdown(); }
#ifdef RUTIS_RESIDENT
void Host::set_unavailable_suffix(std::function<std::string(const char*)> format) {
    impl_->core.set_unavailable_suffix(std::move(format));
}
#endif
Json Host::check(const fs::path& file) {
    // The probe owns its own sessions, references and protocol dispatcher.
    // No apply runs, including native constructors and the loader service.
    Host probe({impl_->native.begin()+1,impl_->native.end()},impl_->registry);
    probe.impl_->project_state.local_services = impl_->project_state.local_services;
    probe.impl_->project_state.layers = impl_->project_state.layers;
    probe.impl_->checking=true;
    check_native(probe.impl_->native);
    auto plan = probe.impl_->prepare(file,{},read(file,impl_->registry));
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
    impl_->core.set_native_timeout(limit);
    for (auto& [id,peer] : impl_->wire_state.sessions) peer.session->set_timeout(limit);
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
void Host::create_instance(std::string group, std::string id, std::string parent) {
    impl_->instance(group,id,parent,false);
}
void Host::close_instance(const std::string& id) { impl_->instance({},id,{},true); }
Json Host::call_instance(const std::string& id, const std::string& service,
                         const std::string& method, const Json& args) {
    auto& labels=impl_->project_state.current.scopes.at(id);
    if (!labels.contains(service)) return call(service,method,args);
    auto value=impl_->core.call_scoped(service,labels.at(service),method,args);
    impl_->settle();
    impl_->prune(impl_->project_state.current.sessions);
    return value;
}
void Host::enable_config_edits(bool enabled) { impl_->project_state.editing=enabled; }
void Host::load(const fs::path& file, const Names& refresh) {
    impl_->update(full_path(file),refresh,read(file,impl_->registry),false);
}
void Host::load_transactional(const fs::path& file, const Names& refresh, Cleanup before_commit) {
    impl_->update(full_path(file),refresh,read(file,impl_->registry),false,before_commit);
}
void Host::poll(Millis timeout) {
    if (impl_->wire_state.sessions.empty() && impl_->project_state.current.ports.empty() && impl_->nodes.dialing.empty() &&
        impl_->nodes.accepting.empty() && impl_->nodes.links.empty()) {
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
    size_t pending=0;
    for (auto& [key,peer] : impl_->wire_state.sessions) pending+=peer.session->in_flight();
    result["graph"]=std::move(graph);
    result["modules"]=std::move(modules);
    result["extensions"]=impl_->registry.extensions();
    result["resources"]={{"sessions",impl_->wire_state.sessions.size()},{"listeners",impl_->bus.listeners.size()},
                         {"wire_calls",pending},{"links",impl_->nodes.links.size()}};
    return result;
}
Json Host::status() const {
    Json rows = Json::object(), processes = Json::object(), services=Json::object();
    for (auto& [id,d] : impl_->core.diagnostics()) if (id!=builtin)
        rows[id] = {{"state",state(d.state)},{"missing",d.missing},{"error",d.error},{"generation",d.generation}};
    for (auto& [version,rt] : impl_->project_state.current.processes) {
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
    Json ports=Json::object();
    for (auto& [id,port] : impl_->project_state.current.ports) if (port) ports[id]=port->bound;
    return {{"rows",rows},{"services",services},{"runtimes",processes},
            {"connections",impl_->nodes.connections(impl_->project_state.current)},{"listeners",ports},
            {"instances",impl_->project_state.current.instances},{"calls",impl_->project_state.counts}};
}
} // namespace rutis
