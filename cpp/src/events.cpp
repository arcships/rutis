#include "loader.hpp"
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
Cleanup EventBus::subscribe(Context ctx,const std::string& name,EventRoute fn,unsigned serial) {
    if (name.empty() || name.starts_with("internal/") || !fn) throw std::runtime_error("invalid listener");
    Listener item{nullptr,std::to_string(serial),ctx.id(),name,"sync",ctx.id(),false};
    item.serial=serial;
    item.enabled=[ctx]{return ctx.active();};
    item.handler=std::move(fn);
    listeners.push_back(std::move(item));
    return [this,serial]{remove(serial);};
}
void EventBus::remove(unsigned id) {
    std::erase_if(listeners,[&](auto& l){return !l.session && l.serial==id;});
}
uint64_t Host::on(std::string name, Handler handler, bool prepend, bool global) {
    if (!handler || name.empty() || name.starts_with("internal/")) throw std::invalid_argument("invalid host listener");
    auto id=++impl_->serial;
    Listener entry{nullptr,std::to_string(id),"host",name,"sync","host",global,std::move(handler)};
    entry.serial=id;
    entry.prepend=prepend;
    auto& list=impl_->bus.listeners;
    list.insert(prepend ? list.begin() : list.end(),entry);
    return id;
}
void Host::off(uint64_t id) {
    impl_->bus.remove(id);
}
Json Host::dispatch(const std::string& name, const std::string& mode, const Json& args) {
    auto value=impl_->event(nullptr,{{"row","host"},{"mode",mode},{"name",name},{"args",args}});
    impl_->settle();
    impl_->prune(impl_->project_state.current.sessions);
    return value;
}
// Never publish a staged change that might still roll back. Callers drain
// this queue only after the transaction or the scheduler turn has finished.
void Host::Impl::publish_rows() {
    if (bus.changes.empty()) return;
    auto batch=std::exchange(bus.changes,{});
    for (auto& item : batch) {
        try {
            event(nullptr,{{"row","host"},{"mode","emit"},{"name","rutis/row"},{"args",Json::array({item})}});
        } catch (const std::exception& e) {
            std::cerr << "rutis/row: " << e.what() << '\n';
        }
    }
}
Json Host::Impl::event(Session* session, const Json& request) {
    ++wire_state.pumping;
    struct Guard { unsigned& count; ~Guard(){ --count; } } guard{wire_state.pumping};
    auto connection=session && session->remote && !request.contains("row");
    auto row = connection ? session->endpoint : request.at("row").get<std::string>();
    auto name = request.at("name").get<std::string>();
    auto mode = request.at("mode").get<std::string>();
    if (session && !connection && (!wire_state.live.contains({session,row}) || !wire_state.live.at({session,row}).ctx.active()))
        throw std::runtime_error("event from unloaded row");
    if (name.empty() || (session && name.starts_with("rutis/")) || name.starts_with("internal/"))
        throw std::runtime_error("reserved event: " + name);
    if (mode != "emit" && mode != "serial" && mode != "bail" && mode != "parallel" && mode != "waterfall")
        throw std::runtime_error("unsupported event mode: " + mode);
    auto& events = project_state.staging ? project_state.staging->events : project_state.current.events;
    if (events.contains(name) && events.at(name).at("mode") != mode) {
        auto expected=events.at(name).at("mode").text();
        auto why = "event mode mismatch: " + name + " expected " + expected + ", got " + mode;
        if (events.at(name).value("on_mismatch","warn") == "error") throw std::runtime_error(why);
        if (bus.warned[row].insert(Json::array({name,expected,mode}).dump()).second) std::cerr << why << '\n';
    }
    std::vector<Listener> snapshot;
    Json descriptions = Json::array();
    for (auto& l : bus.listeners) {
        if (l.name != name || !visible(l)) continue;
        snapshot.push_back(l);
        if (l.global || !request.contains("filter")) continue;
        auto owner=l.session && !l.connection && !nodes.linked(l.session) ? &wire_state.live.at({l.session,l.row}) : nullptr;
        Json descriptor = {{"row",owner ? owner->definition : l.row},{"runtime",nodes.linked(l.session) ? l.runtime : l.session ? l.session->endpoint : "host"},
            {"scope",owner ? owner->scope : Json::array()},{"global",false},{"plugin",l.plugin},{"node",nullptr},
            {"name",name},{"prefix",""}};
        if (l.connection || nodes.linked(l.session)) descriptor["node"]=l.session->endpoint;
        if (l.session==session) descriptor["listener"]=l.id;
        descriptions.push_back(descriptor);
    }
    if (!descriptions.empty()) {
        auto mask = wire_state.refs.call(request.at("filter"),Json::array({descriptions}));
        if (!mask.is_array() || mask.size()!=descriptions.size()) throw std::runtime_error("invalid event filter");
        size_t index = 0;
        std::erase_if(snapshot,[&](auto& l){ return !l.global && !mask.at(index++).get<bool>(); });
    }
    auto dispatch = std::to_string(++serial);
    auto still_here = [&](auto& l) {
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
            return l.session->control("events.call",Json::array({call}));
        };
        return run(0);
    }
    struct Started { Listener listener; Json reply, error; };
    std::vector<Started> pending;
    for (auto& l : snapshot) {
        if (!still_here(l)) continue;
        if (mode=="bail" && l.kind=="async")
            throw RemoteError({{"name","AsyncListener"},{"message","async listener of " + name}});
        if (mode=="serial" || mode=="bail") {
            auto result = l.session ? l.session->control("events.call",Json::array({make_call(l)}))
                                    : l.handler(request.at("args"),{});
            if (!result.is_null() && result!=false) return result;
        } else {
            try {
                if (mode=="emit" && nodes.linked(l.session)) l.session->emit_remote(make_call(l),l.row);
                else if (l.session) pending.push_back({l,l.session->begin_event(make_call(l)),nullptr});
                else l.handler(request.at("args"),{});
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
                if (mode=="emit") l.session->observe_event(l.row,name,started.reply);
                else l.session->finish_parallel(started.reply);
            }
            catch (const std::exception& e) { error=failure(e); }
        }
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
