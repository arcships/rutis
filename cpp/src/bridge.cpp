#include "loader.hpp"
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
        if (scoped(name,owner.labels) != id) throw std::runtime_error("invalid service scope");
        auto& slot = wire_state.slots.try_emplace(key, Slot{row,info.at("methods"),{}}).first->second;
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
    if (version <= slot.version) return;
    slot.version = version;
    auto& owner = wire_state.live.at({&session,slot.row});
    if (!slot.handle.empty()) {
        owner.ctx.withdraw(name);
        wire_state.releases.emplace_back(&session, std::exchange(slot.handle,{}));
    }
    if (owner.ending || args.at(1).is_null()) return;
    auto handle = args.at(1).get<std::string>();
    auto methods = slot.methods;
    owner.ctx.provide(name, {methods,[this,&session,handle,methods,name](auto& method, auto& values) {
        auto& plan=project_state.staging ? *project_state.staging : project_state.current;
        if (plan.metrics) {
            Json& count=project_state.counts[name+"."+method];
            count=count.is_null() ? uint64_t(1) : count.get<uint64_t>()+1;
        }
        return session.invoke(handle, method, values, methods.at(method) == "sync");
    },[&session,handle,methods](const std::string& method,const Json& args,AsyncSink sink){
        session.invoke_async(handle,method,args,methods.at(method)=="sync",std::move(sink));
    }});
    slot.handle = std::move(handle);
}
Json Host::Impl::dispatch(Session& session, const std::string& target, const std::string& method, const Json& args) {
    if (target.starts_with("host:")) {
        auto [context,name] = wire_state.leases.at({&session,target.substr(5)});
        return context.call(name,method,args);
    }
    if (!target.empty()) throw std::runtime_error("unknown call target");
    if (session.remote && (method=="link.offers" || method.starts_with("services.") ||
        (nodes.linked(&session) && method!="events.on" && method!="events.off" && method!="rows.failed" && method!="rows.ended")))
        return incoming(session,method,args);
    if (method == "service") service(session,args);
    else if (method == "events.on") {
        auto& r = args.at(0);
        Listener l{&session,r.at("id").text(),r.contains("row") && r.at("row").is_string() ? r.at("row").text() : session.endpoint,r.at("name").text(),r.at("kind").text(),r.value("plugin",""),r.value("global",false)};
        if (l.name.starts_with("internal/")) throw std::runtime_error("event " + l.name + " is internal to its runtime");
        for (auto& other : bus.listeners) if (other.session==&session && other.id==l.id)
            throw std::runtime_error("duplicate listener");
        l.serial=++serial;
        l.connection=session.remote && !r.contains("row");
        l.prepend=r.value("prepend",false);
        if (r.contains("runtime") && r.at("runtime").is_string()) l.runtime=r.at("runtime").text();
        if (nodes.linked(&session)) {
            auto epoch=nodes.links.at(&session).epochs["events"];
            if (epoch && !l.id.starts_with(std::to_string(epoch)+".")) return nullptr;
        }
        if (l.connection || nodes.linked(&session) || !wire_state.live.at({&session,l.row}).ending)
            bus.listeners.insert(r.value("prepend",false) ? bus.listeners.begin() : bus.listeners.end(),l);
    } else if (method == "events.off") {
        auto ids = args.at(0).get<Names>();
        std::erase_if(bus.listeners, [&](auto& l){ return l.session == &session && ids.contains(l.id); });
    } else if (method == "events.dispatch") return event(&session,args.at(0));
    else if (method == "rows.failed" || method == "rows.ended") {
        auto& owner = wire_state.live.at({&session,args.at(0).get<std::string>()});
        if (!owner.ending) wire_state.failures.emplace_back(owner.ctx, args.size()>1 ? args.at(1).dump() : "row ended");
    } else throw std::runtime_error("unknown control operation " + method);
    return nullptr;
}
void Host::Impl::apply(const Descriptor& d, Context ctx, const Json& config) {
    if (!d.runtime->session) throw std::runtime_error("runtime is down");
    auto& session = *d.runtime->session;
    auto key = "r" + std::to_string(++serial);
    if (nodes.linked(&session)) {
        Key row{&session,key};
        wire_state.live.emplace(row,Live{ctx,d.isolate,d.scope,d.row});
        ctx.effect([this,row] {
            wire_state.live.erase(row);
            auto& link=nodes.links.at(row.first);
            link.retired.insert(row.second);
            for (auto& [name,imp] : link.imports)
                if (imp.projected && imp.owner==row.second) imp.target.reset();
            if (row.first->fault.empty()) row.first->notify("rows.unload",Json::array({row.second}));
        });
        Json place={{"id",ctx.id()},{"scope",d.scope}};
        session.control("rows.load",Json::array({key,d.entry,config,Json::array(),Json::array(),Json::object(),place}));
        return;
    }
    Key row{&session,key};
    // The public service keeps its logical scope. On the wire, give every
    // generation a private slot so the previous handle can survive staging.
    auto exports = d.schema.value("provides",Json::object());
    auto labels = d.isolate;
    auto label = std::string("\1") + key;
    for (auto& [name,methods] : exports.items()) labels[name] = label;
    auto id = ctx.id();
    for (auto& slot : wire_state.publications[id])
        if (slot.first==&session) labels[slot.second.substr(0,slot.second.find('\0'))] = label;
    wire_state.live.emplace(row,Live{ctx,labels,d.scope,d.row});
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
        labels[name] = label;
        Key lease{&session,scoped(name,labels)};
        wire_state.leases.emplace(lease,std::make_pair(ctx,name));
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
        std::erase_if(bus.listeners,[&](auto& l){ return l.session == row.first && l.row == row.second; });
        if (row.first->fault.empty()) row.first->control("rows.unload",Json::array({row.second}));
    });
    Json place = {{"id",d.row},{"scope",d.scope}};
    session.control("rows.load",Json::array({key,d.entry,config,isolate,d.wire_inject,exports,place}));
}
} // namespace rutis
