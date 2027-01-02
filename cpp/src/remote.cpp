#include "loader.hpp"
#include "transition.hpp"
#include "dependencies.hpp"
#include "paths.hpp"
#include <rutis/config.hpp>
#include <algorithm>
#include <charconv>
#include <limits>
#include <iostream>

namespace rutis {
namespace {
uint64_t event_epoch(const std::string& id) {
    auto dot=id.find('.');
    if (!dot || dot==id.npos) return 0;
    uint64_t epoch=0;
    auto end=id.data()+dot;
    auto parsed=std::from_chars(id.data(),end,epoch);
    return parsed.ec==std::errc{} && parsed.ptr==end ? epoch : 0;
}
Json checked(const Json& schema,const Json& config) {
    auto result=check_config(schema.value("config",Json(nullptr)),config);
    if (!result.errors.empty()) throw std::runtime_error(result.errors.front());
    return result.config;
}
std::string listener_key(const Listener& item) {
    return std::to_string(item.serial);
}
}
void detail::Link::forget_events(Session& peer,std::vector<Listener>& listeners,uint64_t before) {
    if (before<=floor) return;
    floor=before;
    std::erase_if(listeners,[&](auto& item) {
        auto epoch=event_epoch(item.id);
        return item.session==&peer && epoch && epoch<floor;
    });
}
void detail::Link::offer_events(Session& peer,std::vector<Listener>& listeners,uint64_t epoch) {
    if (epoch) {
        shown=std::max(shown,epoch);
        forget_events(peer,listeners,epoch);
    } else if (shown) forget_events(peer,listeners,shown+(shown<std::numeric_limits<uint64_t>::max()));
}
bool detail::Link::accept_event(Session& peer,std::vector<Listener>& listeners,const std::string& id) {
    auto epoch=event_epoch(id);
    if (epoch && epoch<floor) return false;
    if (epoch) forget_events(peer,listeners,epoch);
    std::erase_if(listeners,[&](auto& item){return item.session==&peer && item.id==id;});
    return true;
}
Service Host::Impl::imported_service(Session& peer,const std::string& name,Imported imp) {
    auto check=[this,imp,key=&peer,name,epoch=nodes.links.at(&peer).index] {
        auto link=nodes.links.find(key);
        if (link==nodes.links.end() || link->second.index!=epoch) throw std::runtime_error("peer-gone: session replaced");
        auto& slot=link->second.imports.at(name);
        if (!slot.target || slot.version!=imp.version || !key->fault.empty())
            throw std::runtime_error("remote service withdrawn");
    };
    return {imp.shape,[this,imp,check](const std::string& m,const Json& args) {
        check();
        return wire_state.refs.method(*imp.target,m,args,imp.shape.at(m)=="sync");
    },[this,imp,check](const std::string& m,const Json& args,AsyncSink sink) {
        check();
        wire_state.refs.method_async(*imp.target,m,args,imp.shape.at(m)=="sync",std::move(sink));
    }};
}
void Host::Impl::plan_links(Desired& plan) {
    plan.connected.clear();
    plan.remote_errors.clear();
    Names used;
    for (auto& p : plan.plugins) used.insert(p.id);
    for (auto& spec : plan.remote) used.insert(spec.id);
    // A runtime only supplies descriptors after mounting. Unreachable
    // connections leave their rows pending without blocking local startup.
    auto add=[&](const std::string& id,const std::string& entry,const std::shared_ptr<Runtime>& rt,
                 const Json& schema,const Json& config,Names extra,Labels labels,const Json& scope,const std::string& logical) {
        auto inject=schema.value("inject",Names{});
        inject.insert(extra.begin(),extra.end());
        auto shape=schema.value("provides",Json::object());
        if (!scope.empty()) {
            auto& outer=plan.scopes.at(scope.at(scope.size()-1).at("id").text());
            labels.insert(outer.begin(),outer.end());
        }
        Descriptor d{rt,entry,schema,scope,labels,inject,extra,logical};
        auto revision=Json::array({rt->version,entry,scope,schema,extra}).dump();
        Plugin p{id,revision,inject,[this,d](Context ctx,const Json& value){apply(d,ctx,value);},
            checked(schema,config),schema.value("optional",Names{}),labels,shape,schema.value("announces",false)};
        p.definition=logical;
        p.plugin_name=entry;
        p.scope=scope;
        bind_runtime(p,*rt,entry);
        validate(p);
        plan.connected.push_back(std::move(p));
    };
    for (auto& [s,l] : nodes.links) {
        if (!s->fault.empty() || !plan.routes.contains(l.route) || plan.routes.at(l.route)!=l.config) continue;
        bool node=nodes.linked(s);
        if ((!node && s->supports("runtime")) || (node && l.families.contains("rows"))) for (auto& spec : plan.remote) if (spec.route==l.route) {
            try {
                if (!l.schemas.contains(spec.entry)) {
                    auto schema=s->control("rows.schema",Json::array({spec.entry}));
                    l.schemas.emplace(spec.entry,std::move(schema));
                }
                add(spec.id,spec.entry,l.runtime,l.schemas.at(spec.entry),spec.row.value("config",Json(nullptr)),
                    spec.row.value("inject",Names{}),spec.labels,spec.scope,plan.placements.at(spec.id).row);
            } catch (const std::exception& e) {
                if (&plan!=&project_state.current && core.diagnostics().contains(spec.id)) throw;
                plan.remote_errors[spec.id]=e.what();
            }
        }
        for (auto& [key,h] : l.hosted) {
            if (!l.latest(h)) continue;
            if (!used.insert(h.id).second) throw std::runtime_error("duplicate hosted row");
            add(h.id,h.source.entry,h.source.runtime,h.source.schema,h.config,h.extra,{},Json::array(),h.logical);
            plan.connected.back().revision+="#"+std::to_string(h.generation);
        }
        // Group publications by their provider. A conflict fails just this
        // provider. A withdrawal keeps its version tombstone for this session.
        std::map<std::string,std::map<std::string,Imported>> groups;
        for (auto& [name,imp] : l.imports) if (imp.target && !imp.projected) groups[imp.owner][name]=imp;
        for (auto& [owner,group] : groups) {
            auto id=s->endpoint+":"+owner;
            if (!used.insert(id).second) {plan.remote_errors[id]="duplicate remote provider"; continue;}
            std::string revision=std::to_string(l.index);
            for (auto& [name,imp] : group) revision+=Json::array({name,imp.version}).dump();
            Plugin p{id,revision,{},[this,group,s,id](Context ctx,const Json&) {
                for (auto& [name,imp] : group) {
                    auto providers=core.providers();
                    if (providers.contains(name))
                        throw std::runtime_error(id+": "+name+" is provided here by row "+providers.at(name)+": not registered from "+s->endpoint);
                    ctx.provide(name,imported_service(*s,name,imp));
                }
            },Json::object(),{},{}};
            p.host_adapter=true;
            plan.connected.push_back(std::move(p));
        }
    }
}
// A node answering rows.load/update must not acknowledge a rejected
// candidate. Use the same staging and reverse cleanup as a local edit.
void Host::Impl::commit_hosted(Session& session) {
    if (project_state.changing) throw std::runtime_error("configuration is busy");
    project_state.changing=true;
    struct Reset {bool& flag; ~Reset(){flag=false;}} reset{project_state.changing};
    auto old=project_state.current.connected;
    auto previous=project_state.current.remote_errors;
    auto checkpoint=bus.changes.size();
    try {
        plan_links(project_state.current);
        core.reconcile_transactional(project_state.current.available(),[&] {
            if (!session.fault.empty()) throw std::runtime_error(session.fault);
            for (auto& [ctx,why] : wire_state.failures)
                if (ctx.active()) throw std::runtime_error(ctx.id()+": "+why);
        });
    } catch (...) {
        project_state.current.connected=std::move(old);
        project_state.current.remote_errors=std::move(previous);
        bus.changes.resize(checkpoint);
        throw;
    }
    publish_link(session,nodes.links.at(&session));
}
Json Host::Impl::incoming(Session& s,const std::string& method,const Json& args) {
    auto& l=nodes.links.at(&s);
    if (method=="link.offers") {
        auto& offer=args.at(0);
        auto version=offer.at("version").get<uint64_t>();
        if (!transition::fresh(version,l.offers)) return nullptr;
        auto families=offer.at("families").get<Names>();
        if (!l.offers && s.supports("runtime") && !nodes.linked(&s))
            s.notify("link.offers",Json::array({{{"families",Json::array({"services","events"})},
                {"version",1},{"since",{{"services",1},{"events",1}}}}}));
        auto since=offer.value("since",Json::object());
        for (auto family : {"services","events","rows"}) {
            auto epoch=families.contains(family) ? (since.contains(family) ? since.at(family).get<uint64_t>() : 1) : 0;
            if (epoch==l.epochs[family]) continue;
            l.epochs[family]=epoch;
            if (std::string(family)=="services") l.exported.clear();
            if (std::string(family)=="rows") {l.schemas.clear(); nodes.remote_dirty=true;}
            if (std::string(family)=="events") {
                l.announced.clear();
                l.offer_events(s,bus.listeners,epoch);
            }
        }
        l.families=std::move(families);
        l.offers=version;
        return nullptr;
    }
    if (method=="services.announce" || method=="services.withdraw") {
        auto& info=args.at(0);
        auto name=info.at("name").text();
        valid(name);
        if (name.starts_with("rutis/")) throw std::runtime_error("reserved service");
        if (method=="services.announce" && (project_state.imports==Publication::refuse ||
            (project_state.imports==Publication::allow_list && !project_state.import_names.contains(name))))
            throw std::runtime_error("service import refused: "+name);
        auto version=info.at("version").get<uint64_t>();
        auto& previous=l.imports[name];
        if (!transition::fresh(version,previous.version)) return nullptr;
        Imported next;
        next.version=version;
        if (method=="services.announce") {
            next.owner=info.at("plugin").text();
            valid(next.owner);
            next.shape=info.at("shape");
            validate_methods(next.shape);
            next.via=info.value("via",Names{});
            next.via.insert(s.endpoint);
            if (next.via.size()>64 || next.via.contains(project_state.current.document.value("id","host"))) return nullptr;
            auto& service=info.at("service");
            if (service.is_object()) for (auto& [m,kind] : next.shape.items())
                if (!service.contains(m)) throw std::runtime_error("missing service method");
            next.target=wire_state.refs.hold(service);
        }
        // For a row launched on a node, the wire key names its owning
        // Context here. Late announcements cannot resurrect a retired row.
        if (previous.projected && previous.target) {
            auto owner=wire_state.live.find({&s,previous.owner});
            if (owner!=wire_state.live.end()) owner->second.ctx.withdraw(name);
        }
        if (next.target && nodes.linked(&s)) {
            auto owner=wire_state.live.find({&s,next.owner});
            if (l.retired.contains(next.owner)) next.target.reset();
            else if (owner!=wire_state.live.end()) {
                next.projected=true;
                auto ctx=owner->second.ctx;
                try {
                    ctx.provide(name,imported_service(s,name,next));
                } catch (const std::exception& e) {
                    wire_state.failures.emplace_back(ctx,e.what());
                    next.target.reset();
                }
            }
        }
        previous=std::move(next);
        nodes.remote_dirty=true;
        return nullptr;
    }
    if (!nodes.linked(&s)) throw std::runtime_error("node capability required");
    if (method=="events.call") return linked_event(s,args.at(0));
    if (method=="mount") return {{"services",Json::object()},{"features",{"rows.v2","hosts","leaf","scopes"}},{"plugins",nullptr}};
    if (method=="hosts.provide" || method=="hosts.withdraw" || method=="dispose" || method=="release") return nullptr;
    // An asynchronous unload, service withdrawal or another peer's
    // reconciliation can still be running when the next load arrives.
    // Serialize those requests without replacing or replaying the call.
    if (project_state.changing && (method=="rows.load" || method=="rows.update" || method=="rows.schema")) {
        defer(s.deferred_work(args.dump().size(),[this,&s,index=l.index,method,args] {
            auto link=nodes.links.find(&s);
            if (link==nodes.links.end() || link->second.index!=index || !s.fault.empty())
                throw std::runtime_error("connection ended before "+method);
            return incoming(s,method,args);
        }));
        return nullptr;
    }
    if (method=="rows.unload") {
        auto key=args.at(0).text();
        l.unloaded.insert(key);
        auto old=l.hosted.find(key);
        if (old!=l.hosted.end()) {
            auto entry=old->second.entry;
            l.hosted.erase(old);
            if (std::none_of(l.hosted.begin(),l.hosted.end(),[&](auto& kv){return kv.second.entry==entry;}))
                l.unused[entry]=Clock::now();
        }
        nodes.remote_dirty=true;
        return nullptr;
    }
    if (method=="rows.update") {
        auto key=args.at(0).text();
        auto& row=l.hosted.at(key);
        if (!l.latest(row) || project_state.changing) throw std::runtime_error("row not current");
        auto config=checked(row.source.schema,args.at(1));
        auto old=std::exchange(row.config,std::move(config));
        try { commit_hosted(s); }
        catch (...) {
            if (l.hosted.contains(key)) l.hosted.at(key).config=std::move(old);
            throw;
        }
        return nullptr;
    }
    if (method!="rows.schema" && method!="rows.load") throw std::runtime_error("unknown node operation");
    bool load=method=="rows.load";
    auto name=args.at(load ? 1 : 0).text();
    valid(name);
    if (!l.catalog.contains(name)) {
        auto sep=name.find(':');
        auto lang=sep==name.npos ? "node" : name.substr(0,sep);
        auto entry=sep==name.npos ? name : name.substr(sep+1);
        auto settings=project_state.current.document.value("runtimes",Json::object());
        // Never accept a command, filesystem root, parent traversal or
        // another host connection from a peer. Use this host's adapters.
        if (entry.empty() || entry.find("..")!=entry.npos || entry.find_first_of(":\\")!=entry.npos ||
            entry.front()=='/' || name.starts_with("rutis-host/") || !settings.contains(lang))
            throw std::runtime_error("plugin not in configured runtimes");
        if (l.catalog.size()>=128) throw std::runtime_error("remote catalog limit");
        Candidates candidates;
        auto src=describe(name,"",settings.at(lang),project_state.current.file.parent_path(),lang,entry,
                          project_state.current.document.value("id","host"),true,candidates);
        l.catalog.emplace(name,std::move(src));
        l.unused[name]=Clock::now()+30s;
    }
    auto& source=l.catalog.at(name);
    if (!load) return {{"config",source.schema.value("config",Json(nullptr))},{"inject",Json::array()},
        {"provides",Json::object()},{"announces",true},{"version",source.schema.value("version",Json(3))}};
    auto key=args.at(0).text();
    valid(key);
    if (l.unloaded.contains(key) || l.hosted.contains(key)) throw std::runtime_error("row key already used");
    auto config=checked(source.schema,args.at(2));
    auto logical=args.size()>6 && args.at(6).is_object() ? args.at(6).value("id",key.c_str()) : key;
    valid(logical);
    auto id=std::string("\1remote/")+std::to_string(l.index)+"/"+logical;
    auto extra=args.size()>4 ? args.at(4).get<Names>() : Names{};
    for (auto& service : extra) {
        valid(service);
        auto from_peer=l.imports.find(service);
        if (!l.exported.contains(service) && (from_peer==l.imports.end() || !from_peer->second.target))
            throw std::runtime_error("service not shared with this peer: "+service);
    }
    l.hosted.emplace(key,Hosted{id,name,source,config,++serial,false,extra,logical});
    try { commit_hosted(s); }
    catch (...) {
        l.hosted.erase(key);
        nodes.remote_dirty=true;
        throw;
    }
    l.unused.erase(name);
    return nullptr;
}
bool Host::Impl::visible(const Listener& item) const {
    if (!item.session) return !item.enabled || item.enabled();
    if (!item.session->fault.empty()) return false;
    if (item.connection || nodes.linked(item.session)) return nodes.links.contains(item.session);
    auto it=wire_state.live.find({item.session,item.row});
    return it!=wire_state.live.end() && it->second.ctx.active() && !it->second.ending;
}
Json Host::Impl::linked_event(Session& s,const Json& call) {
    auto& table=nodes.links.at(&s).announced;
    auto found=std::find_if(table.begin(),table.end(),[&](auto& kv){return kv.second==call.at("listener");});
    if (found==table.end()) throw std::runtime_error("listener withdrawn");
    for (auto l : bus.listeners) if (listener_key(l)==found->first && visible(l) && !nodes.linked(l.session)) {
        if (l.name!=call.at("name")) throw std::runtime_error("wrong event name");
        if (l.session) {
            auto forwarded=call;
            forwarded["listener"]=l.id;
            forwarded["own"]=false;
            return l.session->control("events.call",Json::array({forwarded}));
        }
        Host::Next next;
        auto alive=std::make_shared<bool>(true);
        struct End { bool& v; ~End(){v=false;} } end{*alive};
        if (call.contains("next")) next=[this,alive,token=call.at("next")] {
            if (!*alive) throw std::runtime_error("waterfall expired");
            return wire_state.refs.call(token,Json::array());
        };
        return l.handler(call.at("args"),next);
    }
    throw std::runtime_error("listener withdrawn");
}
void Host::Impl::publish_link(Session& s,Link& l) {
    if (!l.hosted.empty()) {
        auto status=core.diagnostics();
        for (auto& [key,h] : l.hosted) if (l.latest(h) && !h.reported && status.contains(h.id) && status.at(h.id).state==State::failed) {
            s.notify("rows.failed",Json::array({key,status.at(h.id).error}));
            h.reported=true;
        }
    }
    if (l.families.contains("services")) {
        auto services=core.publications();
        Names sent;
        for (auto& [name,p] : services) {
            if (name.starts_with("rutis/") || project_state.local_services.contains(name)) continue;
            auto plugin=p.owner==builtin ? std::string("host") : p.owner;
            Names via{project_state.current.document.value("id","host")};
            for (auto& [peer,other] : nodes.links) {
                auto it=other.imports.find(name);
                if (it!=other.imports.end()) {
                    auto& imp=it->second;
                    auto projected=wire_state.live.find({peer,imp.owner});
                    if ((!imp.projected && p.owner==peer->endpoint+":"+imp.owner) ||
                        (imp.projected && projected!=wire_state.live.end() && projected->second.ctx.id()==p.owner))
                        via.insert(imp.via.begin(),imp.via.end());
                }
                for (auto& [key,h] : other.hosted) if (h.id==p.owner && other.latest(h)) plugin=key;
            }
            if (via.contains(s.endpoint)) continue;
            sent.insert(name);
            if (l.exported[name]==p.generation) continue;
            Json service=Json::object();
            for (auto& [method,kind] : p.methods.items())
                service[method]=wire_state.refs.peer_callback([this,name,method,g=p.generation](Session& from,const Json& args) {
                    auto link=nodes.links.find(&from);
                    if (link==nodes.links.end() || !from.fault.empty()) throw std::runtime_error("connection expired");
                    auto who=std::make_shared<Caller>();
                    who->endpoint=from.endpoint;
                    who->owner=link->second.route;
                    who->generation=link->second.index;
                    return core.call_generation(name,g,method,args,who);
                });
            Json record={{"name",name},{"plugin",plugin},{"version",++l.version},
                {"service",service},{"shape",p.methods},{"via",via}};
            s.notify("services.announce",Json::array({record}));
            l.exported[name]=p.generation;
        }
        for (auto it=l.exported.begin();it!=l.exported.end();) {
            if (sent.contains(it->first)) {++it;continue;}
            s.notify("services.withdraw",Json::array({{{"name",it->first},{"version",++l.version}}}));
            it=l.exported.erase(it);
        }
    }
    if (!nodes.linked(&s) || !l.families.contains("events")) return;
    Names now,removed;
    for (auto& item : bus.listeners) {
        if (nodes.linked(item.session) || !visible(item) || item.name.starts_with("internal/")) continue;
        auto key=listener_key(item);
        now.insert(key);
        if (l.announced.contains(key)) continue;
        auto id="1."+std::to_string(++l.listener_seq);
        auto owner=item.session && !item.connection ? &wire_state.live.at({item.session,item.row}) : nullptr;
        Json event={{"name",item.name},{"id",id},{"kind",item.kind},{"global",item.global},
            {"plugin",item.plugin},{"prefix",item.prefix},{"prepend",item.prepend},
            {"runtime",item.session ? item.session->endpoint : "host"},{"row",owner ? owner->definition : item.row}};
        s.notify("events.on",Json::array({event}));
        l.announced.emplace(key,id);
    }
    for (auto it=l.announced.begin();it!=l.announced.end();) {
        if (now.contains(it->first)) {++it; continue;}
        removed.insert(it->second);
        it=l.announced.erase(it);
    }
    if (!removed.empty()) s.notify("events.off",Json::array({removed}));
}
} // namespace rutis
