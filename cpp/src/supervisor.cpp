#include "loader.hpp"
#include <algorithm>
#include <iostream>

namespace rutis {
void detail::Runtime::down() {
    auto now = Clock::now();
    if (session && now-started>=60s) delay=1s;
    session=nullptr;
    retry=Clock::time_point::max();
    if (policy!="on-failure") return;
    while (!attempts.empty() && now-attempts.front()>=5min) attempts.pop_front();
    if (attempts.size()>=5) {
        std::cerr << "runtime " << command.endpoint << ": gave up after 5 restarts within 5 minutes\n";
        return;
    }
    retry=now+delay;
    delay=std::min(delay*2,30s);
}

std::vector<Plugin> detail::Desired::available() const {
    auto result=plugins;
    result.insert(result.end(),connected.begin(),connected.end());
    for (auto& [name,rt] : processes) if (!rt->session)
        std::erase_if(result,[&](const auto& p){return rt->rows.contains(p.id);});
    return result;
}

void Host::Impl::pump(Millis timeout) {
    ++wire_state.pumping;
    struct Reset { unsigned& depth; ~Reset() { --depth; } } reset{wire_state.pumping};
    std::vector<Transport*> channels;
    for (auto& [key, peer] : wire_state.sessions) {
        timeout=peer.session->wait_limit(timeout);
        if (peer.session->fault.empty()) channels.push_back(&peer.session->channel());
    }
    if (!nodes.links.empty() || !nodes.accepting.empty() || !nodes.dialing.empty() || !project_state.current.ports.empty())
        timeout=std::min(timeout,2ms);
    wait_transports(channels, timeout);
    for (auto& [key, peer] : wire_state.sessions) peer.session->receive();
}
void Host::Impl::settle() {
    for (auto& [key, peer] : wire_state.sessions)
        if (!peer.session->fault.empty() && !peer.session->remote && project_state.current.sessions.contains(peer.session.get()) && !nodes.retained(peer.session.get())) throw std::runtime_error(peer.session->fault);
    for (auto& [id, why] : std::exchange(wire_state.failures, {}))
        if (id.active()) core.fail(id.id(), why);
    core.poll();
    if (!project_state.changing) publish_rows();

}
void Host::Impl::supervise() {
    if (project_state.changing) return;
    project_state.changing=true;
    struct Reset { bool& changing; ~Reset() { changing=false; } } reset{project_state.changing};
    for (auto& [version,rt] : project_state.current.processes) {
        auto& name=rt->command.endpoint;
        auto s=rt->session;
        if (s && !s->fault.empty()) {
            auto reason=s->fault;
            rt->down();
            project_state.current.sessions.erase(s);
            core.reconcile_async(project_state.current.available());
            prune(project_state.current.sessions);
            if (rt->policy=="exit") throw RuntimeEnded("runtime "+name+" ended ("+reason+"), stopping");
            std::cerr << "runtime " << name << ": down (" << reason << ")\n";
        }
        if (rt->session || Clock::now()<rt->retry) continue;
        rt->attempts.push_back(Clock::now());
        std::cerr << "runtime " << name << ": restarting\n";
        try {
            auto& peer=connect(*rt);
            for (auto& row : project_state.current.report) if (rt->rows.contains(row.at("id").get<std::string>())) {
                auto schema=peer.control("rows.schema",Json::array({row.at("entry")}));
                if (schema!=row.at("schema")) throw std::runtime_error("plugin declaration changed, reload configuration");
            }
            rt->session=&peer;
            rt->started=Clock::now();
            project_state.current.sessions.insert(&peer);
            core.reconcile_async(project_state.current.available());
            std::cerr << "runtime " << name << ": running\n";
        } catch (const std::exception& e) {
            std::cerr << "runtime " << name << ": restart failed: " << e.what() << '\n';
            project_state.current.sessions.erase(rt->session);
            rt->down();
            core.reconcile_async(project_state.current.available());
            prune(project_state.current.sessions);
        }
    }
}

Session& Host::Impl::connect(Runtime& runtime) {
    auto& cmd = runtime.command;
    auto key = ++serial;
    auto link = start_local(cmd);
    runtime.pid = link.process->pid();
    auto peer = std::make_unique<Session>(*link.channel,cmd.endpoint,cmd.host,key,wire_state.refs,
        [this,key](auto& target, auto& method, auto& args) {
            return dispatch(*wire_state.sessions.at(key).session, target, method, args);
        }, [this](Millis ms) { pump(ms); });
    auto& session = *peer;
    wire_state.sessions.emplace(key,Peer{std::move(link),std::move(peer)});
    try { session.set_timeout(30s); session.mount(); session.set_timeout(wire_state.call_timeout); }
    catch (...) { wire_state.refs.sweep(&session); wire_state.sessions.erase(key); throw; }
    return session;
}
void Host::Impl::prune(const std::set<Session*>& keep) {
    if (wire_state.pumping) return;
    // Embedders can repeatedly call load() without calling poll() in between.
    // A release failure after a successful commit cannot undo that commit.
    wire_state.sweep_releases(keep,[this](Session* s){return nodes.retained(s);});
    for (auto& error : core.take_errors()) std::cerr << error << '\n';
}
void SessionStore::sweep_releases(const std::set<Session*>& keep,const std::function<bool(Session*)>& retained) {
    refs.sweep();
    std::erase_if(failures,[](const auto& item){return !item.first.active();});
    for (auto& [session,handle] : std::exchange(releases, {})) {
        if ((!keep.contains(session) && !retained(session)) || !session->fault.empty()) continue;
        try { session->control("release", Json::array({handle})); }
        catch (const std::exception& e) { std::cerr << "release failed: " << e.what() << '\n'; }
    }
    for (auto it = sessions.begin(); it != sessions.end();) {
        auto s = it->second.session.get();
        if (keep.contains(s) || retained(s)) { ++it; continue; }
        try { s->dispose(); }
        catch (const std::exception& e) { std::cerr << e.what() << '\n'; }
        refs.sweep(s);
        if (s->remote && s->fault.empty()) s->channel().close_session(1000);
        std::erase_if(releases, [s](auto& item) { return item.first == s; });
        it = sessions.erase(it);
    }
}
} // namespace rutis
