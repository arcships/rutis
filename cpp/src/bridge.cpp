#include "loader.hpp"
#include "transition.hpp"
#include "reload.hpp"
#include "dependencies.hpp"
#include <algorithm>

namespace rutis {
void Host::Impl::service(Session& session, const Json& args) {
    auto id = args.at(0).get<std::string>();
    auto name = id.substr(0,id.find('\0'));
    auto version = args.at(2).get<uint64_t>();
    Key key{&session,id};
    if (args.size() > 3) {
        auto& info = args.at(3);
        auto row = info.at("row").get<std::string>();
        auto& owner = wire_state.live.at({&session,row});
        detail::valid(name);
        auto expected=scoped(name,owner.labels);
        if (expected==name && owner.labels.contains("")) expected+=std::string(1,'\0')+owner.labels.at("");
        if (expected != id) throw std::runtime_error("invalid service scope");
        const auto& policy=project_state.policy;
        if (!args.at(1).is_null() && !owner.declared.contains(name) &&
            (policy.undeclared==Publication::refuse ||
             (policy.undeclared==Publication::allow_list && !policy.allow.contains(name)))) {
            auto message=name+" is provided by row "+owner.ctx.id()+" without declaring it; ";
            if (policy.undeclared==Publication::refuse)
                message+="the host does not let a runtime publish names it does not declare";
            else {
                message+="the host lets a runtime publish only ";
                bool first=true;
                for (auto& allowed : policy.allow) {
                    if (!first) message+=", ";
                    first=false;
                    message+=allowed;
                }
            }
            if (owner.loading) owner.denied=message;
            else if (!owner.ending) wire_state.failures.emplace_back(owner.ctx,message);
            throw std::runtime_error(message);
        }
        auto& slot = wire_state.slots.try_emplace(key, Slot{row,info.at("methods"),{}}).first->second;
        if (slot.row!=row && project_state.supplied && slot.handle.empty() && !args.at(1).is_null())
            slot=Slot{row,info.at("methods"),{}};
        if (slot.row != row) throw std::runtime_error(name + " is already provided by " + slot.row);
        wire_state.publications[owner.ctx.id()].insert(key);
        if (slot.version < version) slot.methods = info.at("methods");
    }
    auto it = wire_state.slots.find(key);
    if (it == wire_state.slots.end()) {
        if (args.at(1).is_null()) return;
        throw std::runtime_error("unknown service slot: " + name);
    }
    auto& slot = it->second;
    if (version <= slot.version) {
        if (!args.at(1).is_null() && args.at(1)!=slot.handle)
            wire_state.releases.emplace_back(&session,args.at(1).text());
        return;
    }
    slot.version = version;
    auto& owner = wire_state.live.at({&session,slot.row});
    if (!slot.handle.empty()) {
        owner.ctx.withdraw(name);
        wire_state.releases.emplace_back(&session, std::exchange(slot.handle,{}));
    }
    if (args.at(1).is_null()) return;
    if (owner.ending) {
        wire_state.releases.emplace_back(&session,args.at(1).text());
        return;
    }
    auto handle = args.at(1).get<std::string>();
    auto methods = slot.methods;
    try {
        owner.ctx.provide(name, {methods,[this,&session,handle,methods,name](auto& method, auto& values) {
            auto& plan=project_state.staging ? *project_state.staging : project_state.current;
            if (plan.metrics && methods.contains(method) &&
                (project_state.counts.size()<256 || project_state.counts.contains(name+"."+method))) {
                Json& count=project_state.counts[name+"."+method];
                count=count.is_null() ? uint64_t(1) : count.get<uint64_t>()+1;
            }
            return session.invoke(handle, method, values, methods.at(method) == "sync");
        },[&session,handle,methods](const std::string& method,const Json& args,AsyncSink sink){
            session.invoke_async(handle,method,args,methods.at(method)=="sync",std::move(sink));
        }});
    } catch (const std::exception& error) {
        // Service announcements may be one-way. A failed publication must
        // still reject the corresponding generation on this side.
        std::string why=error.what();
        if (why==name+" is already provided by "+builtin)
            why=name+" is already provided by the host: rename it";
        if (owner.loading) owner.denied=why;
        else if (!owner.ending) wire_state.failures.emplace_back(owner.ctx,why);
        throw std::runtime_error(why);
    }
    slot.handle = std::move(handle);
}
Json Host::Impl::dispatch(Session& session, const std::string& target, const std::string& method, const Json& args) {
    if (target.starts_with("host:")) {
        auto name=target.substr(5);
        if (auto rt=project_state.supplied; rt && rt->session==&session && rt->aliases.contains(name)) {
            session.describe_call(name,method);
            return core.call_generation(name,rt->aliases.at(name).generation,method,args);
        }
        auto lease=wire_state.leases.at({&session,name});
        if (lease.name=="rutis/sessions" && method=="open") return open_channel(session,lease,args);
        session.describe_call(lease.name,method);
        if (registered.contains(lease.name) && !session.synchronous_caller()) {
            if (auto call=core.start_bound(lease.ctx,builtin,lease.name,method,args)) {
                if (call->done.load()) return call->get();
                session.defer_call(std::move(call),lease.ctx,args);
                return nullptr;
            }
        }
        return lease.ctx.call(lease.name,method,args);
    }
    if (!target.empty()) throw std::runtime_error("unknown call target");
    if (session.remote && (method=="link.offers" || method.starts_with("services.") ||
        (nodes.linked(&session) && method!="events.on" && method!="events.off" && method!="rows.failed" && method!="rows.ended")))
        return incoming(session,method,args);
    if (method == "service") {
        try { service(session,args); }
        catch (...) {
            // A late announcement can fail before a slot exists. Return its
            // handle after this frame unwinds, unless another live slot owns it.
            if (args.is_array() && args.size()>1 && args.at(1).is_string()) {
                auto& handle=args.at(1).text();
                auto owned=[&](const auto& entry) {
                    return entry.first.first==&session && entry.second.handle==handle;
                };
                Key release{&session,handle};
                auto& pending=wire_state.releases;
                if (!handle.empty() && std::none_of(wire_state.slots.begin(),wire_state.slots.end(),owned) &&
                    std::find(pending.begin(),pending.end(),release)==pending.end())
                    pending.push_back(std::move(release));
            }
            throw;
        }
    }
    else if (method == "events.on") {
        auto& r = args.at(0);
        Listener l{&session,r.at("id").text(),r.contains("row") && r.at("row").is_string() ? r.at("row").text() : session.endpoint,r.at("name").text(),r.at("kind").text(),r.value("plugin",""),r.value("global",false)};
        if (l.name.empty() || l.id.empty() || (l.kind!="sync" && l.kind!="async" && l.kind!="any"))
            throw std::runtime_error("invalid event listener");
        if (l.name.starts_with("internal/")) throw std::runtime_error("event " + l.name + " is internal to its runtime");
        if (!nodes.linked(&session)) {
            for (auto& other : bus.listeners) if (other.session==&session && other.id==l.id)
                throw std::runtime_error("duplicate listener");
        }
        l.serial=++serial;
        l.connection=session.remote && !r.contains("row");
        l.prepend=r.value("prepend",false);
        l.prefix=r.value("prefix",false);
        if (r.contains("runtime") && r.at("runtime").is_string()) l.runtime=r.at("runtime").text();
        if (nodes.linked(&session) && !nodes.links.at(&session).accept_event(session,bus.listeners,l.id)) return nullptr;
        if (l.connection || nodes.linked(&session) || !wire_state.live.at({&session,l.row}).ending)
            bus.listeners.insert(r.value("prepend",false) ? bus.listeners.begin() : bus.listeners.end(),l);
    } else if (method == "events.off") {
        auto ids = args.at(0).get<Names>();
        std::erase_if(bus.listeners, [&](auto& l){ return l.session == &session && ids.contains(l.id); });
    } else if (method == "events.dispatch") return event(&session,args.at(0));
    else if (method == "rows.failed" || method == "rows.ended") {
        auto row=args.at(0).text();
        auto found=wire_state.live.find({&session,row});
        bool current=found!=wire_state.live.end();
        if (!transition::live_key(current,current && found->second.ending)) return nullptr;
        auto& owner=found->second;
        // The next frame in this receive batch must already see the removal.
        // The graph mutation waits for the enclosing request to unwind.
        owner.ending=true;
        std::erase_if(bus.listeners,[&](auto& l){return l.session==&session && l.row==row;});
        wire_state.failures.emplace_back(owner.ctx,args.size()>1 ? args.at(1).dump() : "row ended");
        session.finish_events(row);
    } else throw std::runtime_error("unknown control operation " + method);
    return nullptr;
}
void Host::Impl::apply(const Descriptor& d, Context ctx, const Json& config) {
    auto& plan=project_state.staging ? *project_state.staging : project_state.current;
    // A retained core row can outlive the Desired snapshot it was born in.
    // Resolve its current session by version after each restart or idle stop.
    auto slot=plan.processes.find(d.runtime->version);
    auto rt=slot==plan.processes.end() ? d.runtime : slot->second;
    if (rt->dormant && rt->binary) {
        activate(*rt);
        if (slot!=plan.processes.end()) plan.sessions.insert(rt->session);
    }
    if (!rt->session) throw std::runtime_error("runtime is down");
    auto& session = *rt->session;
    auto key = "r" + std::to_string(++serial);
    if (nodes.linked(&session)) {
        Key row{&session,key};
        wire_state.live.emplace(row,Live{ctx,d.isolate,d.scope,d.row});
        ctx.effect([this,row] {
            wire_state.live.erase(row);
            if (!nodes.links.contains(row.first)) return;
            auto& link=nodes.links.at(row.first);
            link.retired.insert(row.second);
            for (auto& [name,imp] : link.imports)
                if (imp.projected && imp.owner==row.second) imp.target.reset();
            if (row.first->fault.empty()) row.first->notify("rows.unload",Json::array({row.second}));
        });
        Json place={{"id",ctx.id()},{"scope",d.scope}};
        session.control("rows.load",Json::array({key,d.entry,config,Json::array(),d.wire_inject,Json::object(),place}));
        return;
    }
    Key row{&session,key};
    // The public service keeps its logical scope. On the wire, give every
    // generation a private slot so the previous handle can survive staging.
    auto exports = d.schema.value("provides",Json::object());
    auto labels = d.isolate;
    // A lease is scoped to this process and this generation. Never accept
    // a caller-supplied row as proof of ownership of a different lease.
    auto label = std::string("\1") + local_image_id();
    // The SDK test driver uses the same runtime's native synchronous
    // objects. Give only overlapping generations private export names.
    bool direct=project_state.supplied && project_state.supplied->session==&session;
    for (auto& [name,methods] : exports.items())
        if (!direct || wire_state.slots.contains({&session,scoped(name,labels)})) labels[name] = label;
    auto id = ctx.id();
    for (auto& slot : wire_state.publications[id])
        if (slot.first==&session) labels[slot.second.substr(0,slot.second.find('\0'))] = label;
    // Dynamically announced exports have no schema slot. A move between
    // instances can overlap the old generation in the very same session.
    if (!d.scope.empty() && !direct && session.has_default_scope()) {
        // The empty name is reserved on the wire. Use a private fallback
        // even for a service first published after both copies have loaded.
        // Explicit imports and exports retain their own labels.
        labels[""]=label;
    } else if (!d.scope.empty()) {
        for (auto& [wire,live] : wire_state.live) if (wire.first==&session && live.definition==d.row) {
            auto existing=wire_state.publications.find(live.ctx.id());
            if (existing==wire_state.publications.end()) continue;
            for (auto& slot : existing->second) if (slot.first==&session)
                labels[slot.second.substr(0,slot.second.find('\0'))]=label;
        }
    }
    wire_state.live.emplace(row,Live{ctx,labels,d.scope,d.row,false,false,exports});
    ctx.effect([this,row,id] {
        std::erase_if(bus.listeners,[&](auto& l){return l.session == row.first && l.row == row.second;});
        // An older generation with no exports can have removed the empty
        // publication set. The wire row still needs to be retired.
        auto& owned = wire_state.publications[id];
        std::erase_if(owned,[&](const Key& key) {
            if (key.first!=row.first) return false;
            auto slot=wire_state.slots.find(key);
            if (slot==wire_state.slots.end() || slot->second.row!=row.second) return false;
            if (!slot->second.handle.empty()) wire_state.releases.emplace_back(row.first,slot->second.handle);
            wire_state.slots.erase(slot);
            return true;
        });
        if (owned.empty()) wire_state.publications.erase(id);
        bus.warned.erase(row.second);
        wire_state.live.erase(row);
        row.first->finish_events(row.second);
        row.first->join_events(row.second);
    });
    for (auto& [name, methods] : exports.items()) {
        Key slot{&session,scoped(name,labels)};
        if (!wire_state.slots.emplace(slot, Slot{key,methods,{}}).second)
            throw std::runtime_error("duplicate service: " + name);
        wire_state.publications.at(id).insert(slot);
    }
    Names uses = d.inject;
    for (auto& name : d.schema.value("optional", Names{})) uses.insert(name);
    for (auto& name : uses) {
        if (!ctx.has(name)) continue;
        if (exports.contains(name)) throw std::runtime_error("row imports its own export: " + name);
        if (direct) {
            auto provider=wire_state.slots.find({&session,scoped(name,labels)});
            if (provider!=wire_state.slots.end() && !provider->second.handle.empty()) continue;
        }
        labels[name] = label;
        Key lease{&session,scoped(name,labels)};
        wire_state.leases.emplace(lease,Lease{ctx,name,key});
        ctx.effect([this,lease] {
            wire_state.leases.erase(lease);
            if (lease.first->fault.empty())
                lease.first->control("hosts.withdraw",Json::array({lease.second}));
        });
        session.control("hosts.provide",Json::array({name,ctx.methods(name),label}));
    }
    Json isolate = Json::array();
    for (auto& [name,label] : labels) isolate.push_back(Json::array({name,label}));
    ctx.effect([this,row] {
        wire_state.live.at(row).ending = true;
        close_channels(row.first,row.second);
        row.first->finish_events(row.second);
        std::erase_if(bus.listeners,[&](auto& l){ return l.session == row.first && l.row == row.second; });
        if (row.first->fault.empty()) {
            auto& owner=wire_state.live.at(row);
            owner.unloading=true;
            struct End { Live& row; ~End(){row.unloading=false;} } end{owner};
            row.first->control("rows.unload",Json::array({row.second}));
        }
    });
    Json place = {{"id",d.row},{"scope",d.scope}};
    auto& live=wire_state.live.at(row);
    try {session.control("rows.load",Json::array({key,d.entry,config,isolate,d.wire_inject,exports,place}));}
    catch (const RemoteError& error) {
        if (!live.denied.empty()) throw RowRefused(live.denied);
        // Keep the runtime's own frames. Never substitute the host's stack.
        auto graph=error.error.value("graph",Json(nullptr));
        if (graph.contains("nodes") && graph.contains("root") && graph.at("root").contains("value")) {
            auto& root=graph.at("root");
            if (root.at("type")=="reference" && root.at("value").is_number()) {
                auto at=root.at("value").get<uint64_t>();
                if (at<graph.at("nodes").size()) {
                    auto& source=graph.at("nodes").at(at);
                    if (source.contains("stack") && source.at("stack").is_string()) {
                        auto trace=source.at("stack").text();
                        auto first=trace.find("\n    at ");
                        if (first!=trace.npos)
                            throw std::runtime_error("failed in apply: "+std::string(error.what())+
                                                     "\n    in "+ctx.id()+":"+trace.substr(first));
                    }
                }
            }
        }
        throw;
    }
    catch (...) {
        if (!live.denied.empty()) throw RowRefused(live.denied);
        throw;
    }
    live.loading=false;
    if (!live.denied.empty()) throw RowRefused(live.denied);
}
} // namespace rutis
