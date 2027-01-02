#include "loader.hpp"
#include "paths.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace rutis {
namespace {
std::string token_name(std::string row) {
    for (char& c : row) {
        if (c=='-') c='_';
        else if (c>='a' && c<='z') c-='a'-'A';
        else if (c<'0' || c>'9') throw std::runtime_error("invalid connection id: "+row);
    }
    return "RUTIS_TOKEN_"+row;
}
}
void Host::Impl::configure(Desired& plan,const Json& roots) {
    auto& doc=plan.document;
    auto dir=plan.file.parent_path();
    for (auto& item : doc.value("listen",Json::array())) {
        auto name=item.at("name").text(),address=item.at("address").text();
        auto cert=item.value("cert",""),key=item.value("key","");
        if (cert.empty()!=key.empty()) throw std::runtime_error(name+": need both cert and key");
        net::validate(address,true,!cert.empty());
        if (project_state.current.ports.contains(name)) plan.ports[name]=project_state.current.ports.at(name);
        else if (checking) plan.ports[name]=nullptr;
        else {
            if (!cert.empty()) {
                cert=utf8(resolve_path(dir,path_of(cert)));
                key=utf8(resolve_path(dir,path_of(key)));
            }
            plan.ports[name]=net::listen(address,cert,key);
        }
    }
    std::function<void(const Json&,bool)> scan;
    scan=[&](const Json& rows,bool instanced) {
        for (auto& row : rows) {
            if (row.value("disabled",false)) continue;
            if (row.value("group",false)) {scan(row.at("config"),instanced || row.value("instanced",false));continue;}
            auto name=row.at("name").text();
            if (name!="rutis-host/dial" && name!="rutis-host/listen") continue;
            auto id=row.at("id").text();
            if (instanced) throw std::runtime_error(id+": connection cannot be instanced");
            auto key=token_name(id);
            auto token=std::getenv(key.c_str());
            Connection c;
            if (token) c.token=token;
            auto& config=row.at("config");
            if (!config.is_object() || config.size()!=1) throw std::runtime_error(id+": invalid connection config");
            if (name=="rutis-host/dial") {
                c.address=config.at("address").text();
                net::validate(c.address,false);
            } else {
                c.listener=config.at("listener").text();
                if (!plan.ports.contains(c.listener)) throw std::runtime_error(id+": unknown listener "+c.listener);
                if (!checking && c.token.empty()) throw std::runtime_error(id+": set "+key);
                for (auto& [other,r] : plan.routes)
                    if (!c.token.empty() && r.listener==c.listener && r.token==c.token)
                        throw std::runtime_error(id+": duplicate token on "+c.listener);
            }
            plan.routes.emplace(id,c);
        }
    };
    scan(roots,false);
}
Json NodeDirectory::connections(const Desired& current) const {
    Json result=Json::object();
    for (auto& [id,c] : current.routes) {
        Json peers=Json::array();
        for (auto& [s,l] : links) if (l.route==id && s->fault.empty()) peers.push_back(s->endpoint);
        auto it=retry.find(id);
        auto state=!c.listener.empty() ? "listening" : !peers.empty() ? "connected" :
            it!=retry.end() && it->second.at==Clock::time_point::max() ? "stopped" : "connecting";
        result[id]={{"state",state},{"peers",peers},{"error",it==retry.end() ? "" : it->second.error}};
    }
    return result;
}
bool NodeDirectory::retained(Session* s) const {
    if (links.contains(s)) return true;
    for (auto& [peer,l] : links) for (auto& [name,source] : l.catalog)
        if (source.runtime->session==s) return true;
    return false;
}
void Host::Impl::disconnected(const std::string& id,const std::string& reason) {
    auto& r=nodes.retry[id];
    r.error=reason;
    std::cerr << id << ": disconnected (" << reason << "); ";
    if (reason.starts_with("incompatible:")) {
        r.at=Clock::time_point::max();
        std::cerr << "stopped\n";
        return;
    }
    Millis wait=30s;
    if (!reason.starts_with("auth-rejected:")) {
        auto jitter=int(Clock::now().time_since_epoch().count()%401)-200;
        wait=r.delay*(1000+jitter)/1000;
        r.delay=std::min(30000ms,r.delay*2);
    }
    r.at=Clock::now()+wait;
    std::cerr << "retrying in " << wait.count()/1000.0 << "s\n";
}
void Host::revoke_peer(const std::string& route,const std::string& endpoint) {
    auto& routes=impl_->project_state.current.routes;
    auto it=routes.find(route);
    if (endpoint.empty() || it==routes.end() || (!it->second.custom && it->second.listener.empty()))
        throw std::invalid_argument("expected a listening route and peer ID");
    auto& nodes=impl_->nodes;
    nodes.revoked.emplace(route,endpoint);
    for (auto& [s,l]:nodes.links) if (l.route==route && s->endpoint==endpoint) {
        s->fault="peer revoked";
        nodes.remote_dirty=true;
    }
    // If the owner is in a callback, the next safe poll reconciles the rows.
    if (nodes.remote_dirty) impl_->sync_links();
}
void Host::Impl::detach(Session* s) {
    auto& l=nodes.links.at(s);
    std::erase_if(bus.listeners,[s](auto& item){return item.session==s;});
    if (!s->fault.empty() && project_state.current.routes.contains(l.route) && l.config==project_state.current.routes.at(l.route)) {
        if (!l.config.address.empty()) {
            if (Clock::now()-l.since>=60s) nodes.retry[l.route].delay=500ms;
            disconnected(l.route,s->fault);
        } else std::cerr << l.route << ": disconnected " << s->endpoint << " (" << s->fault << ")\n";
    }
    if (s->fault=="replaced by a new connection") s->channel().close_session(4002);
    else if (nodes.revoked.contains({l.route,s->endpoint})) s->channel().close_session(4003);
    else if (l.config.custom) s->channel().close_session(s->fault.empty() ? 1000 : 4003);
    nodes.links.erase(s);
}
void Host::Impl::attach(net::Result result) {
    auto& route=result.row;
    auto& cfg=project_state.current.routes.at(route);
    auto hello=Json::parse(result.hello);
    auto endpoint=hello.at("endpoint").text();
    auto host=project_state.current.document.value("id","host");
    auto key=++serial;
    auto peer=std::make_unique<Session>(*result.stream,endpoint,host,key,wire_state.refs,
        [this,key](auto& target,auto& method,auto& args) {
            return dispatch(*wire_state.sessions.at(key).session,target,method,args);
        },[this](Millis ms){pump(ms);},hello);
    auto admit=[&] {
        if (nodes.revoked.contains({route,endpoint})) {
            result.stream->close_session(4003);
            throw std::runtime_error("peer revoked");
        }
    };
    admit();
    // Authentication and the complete hello precede takeover. Unload the
    // old generation before the new controller can use its row keys.
    for (auto& [s,l] : nodes.links) if (l.route==route && s->endpoint==endpoint) {
        s->fault="replaced by a new connection";
        nodes.remote_dirty=true;
    }
    if (nodes.remote_dirty) sync_links();
    admit(); // Cleanup may have revoked the waiting replacement.
    project_state.changing=true;
    struct Reset { bool& busy; ~Reset(){busy=false;} } reset{project_state.changing};
    auto s=peer.get();
    wire_state.sessions.emplace(key,Peer{{{},std::move(result.stream)},std::move(peer)});
    auto& link=nodes.links[s];
    link.index=key;
    link.route=route;
    link.config=cfg;
    link.runtime=std::make_shared<Runtime>();
    link.runtime->version=key;
    link.runtime->command.endpoint=endpoint;
    link.runtime->session=s;
    try {
        s->set_timeout(5s);
        if (s->supports("runtime")) s->mount();
        s->set_timeout(wire_state.call_timeout);
        Names families{"services","events"};
        if (s->supports("node"))
            families.insert({"mount","rows","row","hosts","host","service","release"});
        // Plain leaf runtimes use mount/hosts. An app with a runtime
        // advertises its services family, which we answer in incoming().
        if (!s->supports("runtime") || nodes.linked(s)) {
            Json since=Json::object();
            for (auto& family : families) since[family]=1;
            s->notify("link.offers",Json::array({{{"families",families},{"version",1},{"since",since}}}));
        }
    } catch (...) {
        nodes.links.erase(s);
        wire_state.refs.sweep(s);
        wire_state.sessions.erase(key);
        throw;
    }
    nodes.retry[route].error.clear();
    std::cerr << route << ": connected" << (cfg.listener.empty() ? "" : " "+endpoint) << '\n';
    nodes.remote_dirty=true;
}
void Host::Impl::network() {
    if (project_state.changing || wire_state.pumping) return;
    accept_channels();
    for (auto& [s,l] : nodes.links) {
        if (!s->fault.empty()) nodes.remote_dirty=true;
        for (auto& [entry,source] : l.catalog) if (source.runtime->session && !source.runtime->session->fault.empty()) {
            s->fault="hosted runtime disconnected";
            nodes.remote_dirty=true;
        }
    }
    if (nodes.remote_dirty) sync_links();
    if (project_state.current.routes.empty() && project_state.current.ports.empty()) return;
    // Expire unclaimed descriptors and retire the process after its last
    // hosted row is gone. Prune closes its session after cleanup.
    for (auto& [s,l] : nodes.links) {
        for (auto it=l.unused.begin();it!=l.unused.end();) {
            if (it->second>Clock::now()) {++it;continue;}
            l.catalog.erase(it->first);
            it=l.unused.erase(it);
        }
    }
    auto hello=Session::hello(project_state.current.document.value("id","host"));
    for (auto& [id,server] : project_state.current.ports) {
        if (nodes.accepting.size()>=32 || nodes.links.size()>=256) break;
        net::Routes routes;
        for (auto& [key,c] : project_state.current.routes) if (c.listener==id) routes.emplace(key,c.token);
        if (auto job=server->accept(routes,hello)) nodes.accepting.push_back(std::move(job));
    }
    for (auto it=nodes.accepting.begin();it!=nodes.accepting.end();) {
        if (!(*it)->finished()) {++it; continue;}
        auto result=(*it)->take();
        it=nodes.accepting.erase(it);
        try {
            if (!result.error.empty()) throw std::runtime_error(result.error);
            attach(std::move(result));
        } catch (const std::exception& e) { std::cerr << "rutis-host: refused connection (" << e.what() << ")\n"; }
    }
    for (auto& [id,c] : project_state.current.routes) {
        if (c.address.empty() || Clock::now()<nodes.retry[id].at) continue;
        if (std::any_of(nodes.links.begin(),nodes.links.end(),[&](auto& kv){return kv.second.route==id;})) continue;
        auto& job=nodes.dialing[id];
        if (!job) job=net::dial(id,c.address,c.token,hello);
        if (!job->finished()) continue;
        auto result=job->take();
        nodes.dialing.erase(id);
        try {
            if (!result.error.empty()) throw std::runtime_error(result.error);
            attach(std::move(result));
        } catch (const std::exception& e) { disconnected(id,e.what()); }
    }
    if (nodes.remote_dirty) sync_links();
}
void Host::Impl::sync_links() {
    if (project_state.changing || wire_state.pumping) return;
    project_state.changing=true;
    struct Reset {bool& flag; ~Reset(){flag=false;}} reset{project_state.changing};
    if (nodes.remote_dirty) {
        nodes.remote_dirty=false;
        std::vector<Session*> retired;
        for (auto& [s,l] : nodes.links) if (!s->fault.empty()) retired.push_back(s);
        plan_links(project_state.current);
        core.reconcile_async(project_state.current.available());
        // A fault that arose during reconciliation needs another pass
        // before a row holding this session can be retired.
        for (auto s : retired) detach(s);
    }
    publish_links();
}
void Host::Impl::publish_links() {
    for (auto& [s,l] : nodes.links) if (s->fault.empty()) {
        try { publish_link(*s,l); }
        catch (const std::exception& e) { s->fault=e.what(); nodes.remote_dirty=true; }
    }
}
} // namespace rutis
