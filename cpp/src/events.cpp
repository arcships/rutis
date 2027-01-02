#include "loader.hpp"
#include "transition.hpp"
#include <algorithm>
#include <iostream>

namespace rutis {
namespace {
Json shifted(Json value, uint64_t offset) {
    if (value.is_array()) for (auto& v : value) v=shifted(v,offset);
    if (value.is_object()) {
        if (value.contains("type") && value.at("type")=="data") return value;
        if (value.contains("type") && value.at("type")=="reference") {
            value["value"]=value.at("value").get<uint64_t>()+offset;
        } else for (auto& [k,v] : value.items()) v=shifted(v,offset);
    }
    return value;
}
Json failure(const std::exception& error) {
    if (auto remote=dynamic_cast<const RemoteError*>(&error)) return remote->error;
    return {{"name","BindingError"},{"message",error.what()}};
}
}
Cleanup EventBus::subscribe(Context ctx,const std::string& name,EventRoute fn,ListenerOptions options,unsigned serial,unsigned site) {
    if (name.empty() || name.starts_with("internal/") || !fn) throw std::runtime_error("invalid listener");
    Listener item{nullptr,std::to_string(serial),ctx.id(),name,options.async_only?"async":"sync",ctx.id(),options.global};
    item.prepend=options.prepend;
    item.prefix=options.prefix;
    item.serial=serial;
    item.site=site;
    item.enabled=[ctx]{return ctx.active();};
    if (options.sync_only && options.async_only) throw std::invalid_argument("conflicting listener modes");
    if (options.sync_only) {
        item.handler=[fn=std::move(fn)](const Json& args,const EventNext& next) -> Json {
            if (!next) return fn(args,next);
            return fn(args,[]() -> Json {
                throw RemoteError({{"name","WaterfallNext"},
                    {"message","a synchronous listener cannot call next in an asynchronous waterfall"}});
            });
        };
    } else item.handler=std::move(fn);
    listeners.insert(options.prepend?listeners.begin():listeners.end(),std::move(item));
    return [this,serial]{remove(serial);};
}
void EventBus::remove(unsigned id) {
    std::erase_if(listeners,[&](auto& l){return !l.session && l.serial==id;});
}
uint64_t Host::on(std::string name, Handler handler, bool prepend, bool global, SourceSite site) {
    if (!handler || name.empty() || name.starts_with("internal/")) throw std::invalid_argument("invalid host listener");
    auto id=++impl_->serial;
    Listener entry{nullptr,std::to_string(id),"host",name,"sync","host",global,std::move(handler)};
    entry.serial=id;
    if (impl_->recorder) entry.site=impl_->recorder->site(site);
    entry.prepend=prepend;
    auto& list=impl_->bus.listeners;
    list.insert(prepend ? list.begin() : list.end(),entry);
    return id;
}
void Host::off(uint64_t id) {
    impl_->bus.remove(id);
}
Json Host::dispatch(const std::string& name, const std::string& mode, const Json& args) {
    if (name.starts_with("rutis/")) throw std::runtime_error("reserved event: "+name);
    auto value=impl_->event(nullptr,{{"row","host"},{"mode",mode},{"name",name},{"args",args}});
    impl_->settle();
    impl_->prune(impl_->project_state.current.sessions);
    return value;
}
// Never publish a staged change that might still roll back. Callers drain
// this queue only after the transaction or the scheduler turn has finished.
void Host::Impl::publish_rows() {
    if (bus.closing || project_state.staging) return;
    std::vector<std::pair<std::string,Json>> events;
    // Only the committed project and live publications can produce notices.
    // Advance the snapshots before dispatch so a reentrant call cannot replay them.
    auto& current=project_state.current;
    for (auto it=bus.runtimes.begin();it!=bus.runtimes.end();) {
        auto rt=current.processes.find(it->first);
        if (rt!=current.processes.end() && rt->second->session) {++it;continue;}
        auto reason=bus.down.contains(it->first) ? bus.down.at(it->first) : "runtime removed";
        events.emplace_back("rutis/runtime",Json{{"runtime",it->second},{"state","down"},{"reason",reason}});
        it=bus.runtimes.erase(it);
    }
    bus.down.clear();
    for (auto& [version,rt] : current.processes) if (rt->session && !bus.runtimes.contains(version)) {
        bus.runtimes[version]=rt->command.endpoint;
        events.emplace_back("rutis/runtime",Json{{"runtime",rt->command.endpoint},{"state","running"},{"reason",nullptr}});
    }
    if (bus.graph_version!=core.publication_epoch()) {
        auto next=core.publications(true);
        for (auto it=bus.services.begin();it!=bus.services.end();) {
            if (next.contains(it->first)) {++it;continue;}
            auto payload=it->second.second;
            payload["available"]=false;
            events.emplace_back("rutis/service",std::move(payload));
            it=bus.services.erase(it);
        }
        for (auto& [key,publication] : next) {
            if (publication.owner==builtin && !registered.contains(key)) continue;
            auto old=bus.services.find(key);
            if (old!=bus.services.end() && old->second.first==publication.generation) continue;
            auto row=publication.owner==builtin ? std::string("host") : publication.owner;
            Json scope=Json::array();
            if (auto place=current.placements.find(row);place!=current.placements.end()) {
                row=place->second.row;
                scope=place->second.scope;
            }
            Json payload={{"name",key.substr(0,key.find('\0'))},{"row",row},{"scope",scope},{"available",true}};
            bus.services[key]={publication.generation,payload};
            events.emplace_back("rutis/service",std::move(payload));
        }
        bus.graph_version=core.publication_epoch();
    }
    auto changes=std::exchange(bus.changes,{});
    for (auto& [name,item] : events) {
        try {event(nullptr,{{"row","host"},{"mode","emit"},{"name",name},{"args",Json::array({item})}});}
        catch (const std::exception& e) {std::cerr<<name<<": "<<e.what()<<'\n';}
    }
    // A listener registered by apply may observe its own running state,
    // never the pending notification that preceded its registration.
    for (auto& change : changes) {
        try {event(nullptr,{{"row","host"},{"mode","emit"},{"name","rutis/row"},
                   {"args",Json::array({change.payload})}},change.registered);}
        catch (const std::exception& e) {std::cerr<<"rutis/row: "<<e.what()<<'\n';}
    }
}
Json Host::Impl::event(Session* session, const Json& request,unsigned registered) {
    ++wire_state.pumping;
    struct Guard { unsigned& count; ~Guard(){ --count; } } guard{wire_state.pumping};
    auto connection=session && session->remote && !request.contains("row");
    auto row = connection ? session->endpoint : request.at("row").get<std::string>();
    auto name = request.at("name").get<std::string>();
    auto mode = request.at("mode").get<std::string>();
    if (bus.closing || wire_state.refs.stopping.load()) throw std::runtime_error("event bus closing");
    if (session && !connection) {
        auto found=wire_state.live.find({session,row});
        if (found==wire_state.live.end() || (!found->second.unloading &&
            (found->second.ending || !found->second.ctx.active())))
            throw std::runtime_error("event from unloaded row");
    }
    if (session && name.starts_with("rutis/"))
        throw RemoteError({{"name","ReservedEvent"},{"message","rutis/* events are emitted by rutis only: "+name}});
    if (name.empty() || name.starts_with("internal/"))
        throw std::runtime_error("reserved event: " + name);
    if (mode != "emit" && mode != "serial" && mode != "bail" && mode != "parallel" && mode != "waterfall")
        throw std::runtime_error("unsupported event mode: " + mode);
    auto& events = project_state.staging ? project_state.staging->events : project_state.current.events;
    bool declared=events.contains(name);
    if (transition::mismatch(name.starts_with("rutis/"),declared,declared && events.at(name).at("mode")!=mode)) {
        auto expected=events.at(name).at("mode").text();
        auto why = "event mode mismatch: " + name + " expected " + expected + ", got " + mode;
        if (events.at(name).value("on_mismatch","warn") == "error") throw std::runtime_error(why);
        if (bus.warned[row].insert(Json::array({name,expected,mode}).dump()).second) std::cerr << why << '\n';
    }
    std::vector<Listener> snapshot;
    Json descriptions = Json::array();
    for (auto& l : bus.listeners) {
        if (l.serial>registered) continue;
        if (!transition::matches(l.prefix,name.starts_with(l.name),l.name==name) || !visible(l)) continue;
        snapshot.push_back(l);
        if (l.global || !request.contains("filter")) continue;
        auto owner=l.session && !l.connection && !nodes.linked(l.session) ? &wire_state.live.at({l.session,l.row}) : nullptr;
        Json descriptor = {{"row",owner ? owner->definition : l.row},{"runtime",nodes.linked(l.session) ? l.runtime : l.session ? l.session->endpoint : "host"},
            {"scope",owner ? owner->scope : Json::array()},{"global",false},{"plugin",l.plugin},{"node",nullptr},
            {"name",l.name},{"prefix",l.prefix}};
        if (!l.session) {
            descriptor["runtime"]=nullptr;
            auto& plan=project_state.staging?*project_state.staging:project_state.current;
            if (auto place=plan.placements.find(l.row);place!=plan.placements.end()) {
                descriptor["row"]=place->second.row;
                descriptor["scope"]=place->second.scope;
                descriptor["plugin"]=place->second.plugin;
                if (auto source=plan.sources.find(l.row);source!=plan.sources.end() && source->second.schema.contains("name"))
                    descriptor["plugin"]=source->second.schema.at("name");
            }
        }
        if (l.connection || nodes.linked(l.session)) descriptor["node"]=l.session->endpoint;
        if (l.session==session) descriptor["listener"]=l.id;
        descriptions.push_back(descriptor);
    }
    if (recorder && mode=="emit" && !snapshot.empty()) recorder->count(Phase::admission);
    if (!descriptions.empty()) {
        Json mask;
        try {mask=wire_state.refs.call(request.at("filter"),Json::array({descriptions}));}
        catch (const std::exception& error) {
            if (mode!="emit") throw;
            auto source=row;
            if (auto found=wire_state.live.find({session,row});found!=wire_state.live.end())
                source=found->second.definition;
            auto message="filter of "+name+" from row "+source+" failed: "+error.what();
            std::cerr<<"rutis: "<<message<<'\n';
            if (session && wire_state.refs.report) wire_state.refs.report(session,row,message);
            return nullptr;
        }
        if (!mask.is_array() || mask.size()!=descriptions.size()) throw std::runtime_error("invalid event filter");
        size_t index = 0;
        std::erase_if(snapshot,[&](auto& l){ return !l.global && !mask.at(index++).get<bool>(); });
    }
    if (recorder && !snapshot.empty()) recorder->count(Phase::selection);
    auto dispatch = std::to_string(++serial);
    auto still_here = [&](auto& l) {
        if (bus.closing || wire_state.refs.stopping.load()) return false;
        return std::any_of(bus.listeners.begin(),bus.listeners.end(),[&](auto& x){
            return x.serial==l.serial && visible(x);
        });
    };
    auto make_call = [&](auto& l) -> Json {
        return {{"listener",l.id},{"dispatch",dispatch},{"own",l.session==session},
                {"mode",mode},{"name",name},{"args",request.at("args")}};
    };
    if (mode=="waterfall") {
        std::function<Json(size_t)> run = [&](size_t i)->Json {
            while (i<snapshot.size() && !still_here(snapshot[i])) ++i;
            if (i==snapshot.size()) return request.contains("terminal")
                ? wire_state.refs.call(request.at("terminal"),request.at("args")) : Json(nullptr);
            if (i>=64) throw std::runtime_error("waterfall too deep");
            auto& l=snapshot[i];
            Measure measured(recorder,Phase::listener,l.session?6:l.site);
            auto call=make_call(l);
            bool called=false;
            auto next=[&,i]() {
                if (std::exchange(called,true)) throw RemoteError({{"name","WaterfallNext"},
                    {"message","next of " + name + " was already called"}});
                return run(i+1);
            };
            if (!l.session) {
                auto alive=std::make_shared<bool>(true);
                struct End { bool& v; ~End(){ v=false; } } end{*alive};
                return l.handler(request.at("args"),[alive,next] {
                    if (!*alive) throw std::runtime_error("waterfall expired");
                    return next();
                });
            }
            auto token=wire_state.refs.callback([&](const Json&) { return next(); });
            struct Expire {
                References& refs;
                const Json& token;
                ~Expire() { refs.expire(token); }
            } expire{wire_state.refs,token};
            call["next"]=token;
            if (l.session==session && session->synchronous_caller())
                return session->own_waterfall(std::move(call));
            return l.session->control("events.call",Json::array({call}));
        };
        return run(0);
    }
    struct Started { Listener listener; Json reply, error; Reading reading={}; };
    std::vector<Started> pending;
    // One start window per broadcast, regardless of how many listeners stall.
    const auto start_by=Clock::now()+100ms;
    for (auto& l : snapshot) {
        if (!still_here(l)) continue;
        if (mode=="bail" && l.kind=="async")
            throw RemoteError({{"name","AsyncListener"},{"message","async listener of " + name}});
        if (mode=="serial" || mode=="bail") {
            Measure measured(recorder,Phase::listener,l.session?6:l.site);
            auto result = l.session ? l.session->control("events.call",Json::array({make_call(l)}))
                                    : l.handler(request.at("args"),{});
            if (!result.is_null() && result!=false) return result;
        } else {
            try {
                Reading reading;
                if (l.session && recorder) reading=std::make_shared<Measure>(recorder,Phase::listener,6);
                if (mode=="emit" && l.session) {
                    auto source=wire_state.live.find({l.session,l.row});
                    auto display=source==wire_state.live.end()?l.row:source->second.definition;
                    l.session->emit_event(make_call(l),l.row,display,start_by,std::move(reading));
                }
                else if (l.session) pending.push_back({l,l.session->begin_event(make_call(l)),nullptr,std::move(reading)});
                else {
                    Measure measured(recorder,Phase::listener,l.site);
                    l.handler(request.at("args"),{});
                }
            } catch (const std::exception& e) { pending.push_back({l,nullptr,failure(e)}); }
            catch (...) { pending.push_back({l,nullptr,{{"name","Error"},{"message","listener threw"}}}); }
        }
    }
    Json nodes=Json::array({nullptr}), children=Json::array();
    for (auto& started : pending) {
        auto& l=started.listener;
        auto& error=started.error;
        if (error.is_null()) {
            try {
                l.session->finish_parallel(started.reply);
            }
            catch (const std::exception& e) { error=failure(e); }
        }
        if (started.reading) started.reading->end(error.is_null()?Outcome::ok:Outcome::error);
        if (error.is_null()) continue;
        if (mode=="emit") {
            std::cerr << "rutis: listener of " << name << " in row " << l.row
                      << " failed: " << error.at("message").text() << '\n';
            continue;
        }
        auto base=nodes.size();
        auto graph=error.value("graph",Json(nullptr));
        if (graph.contains("root") && graph.contains("nodes") && graph.at("nodes").is_array()) {
            children.push_back(shifted(graph.at("root"),base));
            for (auto& node : graph.at("nodes")) nodes.push_back(shifted(node,base));
        } else {
            children.push_back({{"type","reference"},{"value",base}});
            nodes.push_back({{"type","error"},{"name",error.at("name")},{"message",error.at("message")}});
        }
    }
    if (!children.empty()) {
        auto message=std::to_string(children.size())+(children.size()==1 ? " listener of " : " listeners of ")+name+" failed";
        nodes.at(0)={{"type","error"},{"name","AggregateError"},{"message",message},{"errors",children}};
        Json graph={{"root",{{"type","reference"},{"value",0}}},{"nodes",nodes}};
        throw RemoteError({{"name","AggregateError"},{"message",message},{"graph",graph}});
    }
    return nullptr;
}
} // namespace rutis
