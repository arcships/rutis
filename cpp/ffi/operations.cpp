#include "application.hpp"
#include "paths.hpp"
#include <fstream>

namespace rutis::ffi {
namespace {
bool present(const Json& doc,const std::string& field) {
    return doc.contains(field) && !doc.at(field).is_null();
}
Json optional(const Json& doc,const std::string& key) {
    return doc.contains(key)?doc.at(key):Json(nullptr);
}
std::string phase(const std::string& state) {
    if (state=="starting") return "loading";
    if (state=="running") return "active";
    if (state=="stopping") return "unloading";
    if (state.starts_with("waiting")) return "pending";
    return state;
}
Json report(const Json& state,const Json& previous) {
    Json failed=Json::array(),fresh=Json::array();
    for (auto& [id,item] : state.at("rows").items()) if (item.at("state")=="failed") {
        Json failure={{"id",id},{"error",item.at("error")}};
        failed.push_back(failure);
        auto& old=previous.at("rows");
        if (!old.contains(id) || old.at(id)!=item) fresh.push_back(failure);
    }
    return {{"warnings",state.value("warnings",Json::array())},{"issues",Json::array()},
            {"newFailures",fresh},{"failures",failed}};
}
void entries(const Json& rows,const Json& status,Json& out,const std::string& wanted,
             const Json& details,const std::string& parent={},bool disabled=false) {
    for (auto& item : rows) {
        auto id=item.value("id","");
        bool off=disabled || item.value("disabled",false);
        bool group=item.value("group",false);
        auto current=status.value(id,Json::object());
        auto state=phase(current.value("state","pending"));
        if (off) state="disabled";
        else if (group) state="group";
        if (wanted.empty() || wanted==id) {
            auto msg=current.value("error","");
            auto detail=details.value(id,Json::object());
            out.push_back({{"id",id},{"name",item.value("name","")},{"status",state},{"options",item},
                {"parent",parent.empty()?Json(nullptr):Json(parent)},{"schema",optional(detail,"schema")},
                {"meta",optional(detail,"meta")},{"error",msg.empty()?Json(nullptr):Json(msg)},
                {"rejected",optional(detail,"rejected")},{"warnings",detail.value("warnings",Json::array())}});
        }
        if (group) entries(item.at("config"),status,out,wanted,details,id,off);
    }
}
Json change(Host& h,const Json& params) {
    auto action=params.at("action").text();
    Json args=Json::array();
    if (action=="create") {
        Json row=Json::object();
        for (auto key : {"id","name","config","group","instanced","disabled","inject","isolate"})
            if (present(params,key)) row[key]=params.at(key);
        if (row.value("group",false)) {
            row.erase("name");
            if (!row.contains("config") || row.at("config")==Json::object()) row["config"]=Json::array();
        }
        args.push_back(row);
    } else args.push_back(params.at("id"));
    if (action=="move_to" || action=="create") {
        args.push_back(optional(params,"parent"));
        args.push_back(optional(params,"position"));
    } else if (action=="reload_row") action="reload";
    else if (action=="update") args.push_back(params.at("config"));
    else if (action=="rename_module") args.push_back(params.at("name"));
    else if (action=="set_disabled" || action=="set_inject" || action=="set_isolate")
        args.push_back(params.at(action.substr(4)));
    else if (action!="remove") invalid("unknown host edit "+action);
    auto previous=h.status();
    auto id=h.call("rutis/loader",action,args);
    return {{"id",id},{"report",report(h.status(),previous)}};
}
Json start(const Json& params) {
    auto app=std::make_shared<Application>();
    auto id=add(app);
    try {
        return app->run([&](Application& a) -> Json {
            if (present(params,"config") && present(params,"configPath")) invalid("choose config or configPath");
            auto& h=*a.host;
            RuntimePolicy runtimes;
            runtimes.start_configured=true;
            runtimes.poll_channels=[&a]{a.pump_channels();};
            h.set_runtime_policy(std::move(runtimes));
            if (present(params,"localRuntime")) {
                auto& runtime=params.at("localRuntime");
                a.local=runtime.at("name").text();
                auto anchor=present(runtime,"anchor")?detail::path_of(runtime.at("anchor").text()):std::filesystem::current_path();
                a.local_anchor=detail::utf8(detail::full_path(anchor));
                h.local_runtime(a.local,runtime.value("npmDefault",false));
            }
            h.on("rutis/service",[&a](const Json& args,auto&) -> Json {
                auto& value=args.at(0);
                a.announce({{"kind","service_changed"},{"key",value.at("name")},
                            {"change",value.at("available")==true?"provided":"withdrawn"}});
                return nullptr;
            });
            h.on("rutis/row",[&a](const Json& args,auto&) -> Json {
                auto& item=args.at(0);
                auto id=item.at("generation").get<uint64_t>();
                auto next=phase(item.at("phase").text());
                auto previous=a.phases.find(id);
                std::string from=previous==a.phases.end()?"pending":previous->second;
                if (id && next!=from) {
                    a.announce({{"kind","fiber_status"},{"plugin_id",id},{"from",from},{"to",next}});
                    if (next=="unloading" || next=="failed" || next=="stopped") a.phases.erase(id);
                    else a.phases[id]=next;
                }
                if (item.at("state")=="failed") a.announce({{"kind","kernel_error"},{"message",item.at("error")}});
                return nullptr;
            });
            a.persist=params.value("persistEdits",false);
            if (present(params,"configPath")) {
                a.config=detail::full_path(detail::path_of(params.at("configPath").text()));
                a.base=a.config.parent_path();
                if (a.persist) h.load(a.config);
                else {
                    std::ifstream input(a.config);
                    if (!input) throw Fault(2001,"cannot open project");
                    h.load_document(Json::parse(input),a.base);
                }
            } else {
                if (a.persist) invalid("persistEdits requires configPath");
                a.base=std::filesystem::current_path();
                h.load_document(params.value("config",Json::object()),a.base);
            }
            h.enable_config_edits(true);
            auto state=h.status();
            Json listening=Json::array();
            for (auto& [name,address] : state.at("listeners").items())
                listening.push_back({{"name",name},{"address",address}});
            Json result={{"host",std::to_string(id)},{"id",h.document().value("id","host")},
                {"localChannel",nullptr},{"listening",listening},{"warnings",state.value("warnings",Json::array())}};
            if (!a.local.empty()) result["localChannel"]=a.open(params,a.local);
            return result;
        });
    } catch (const Fault&) {drop(id);throw;}
    catch (const std::exception& e) {drop(id);throw Fault(2002,e.what());}
    catch (...) {drop(id);throw;}
}
} // namespace

Json Application::status() const {
    auto state=host->status();
    Json rows=Json::array(),runtimes=Json::array(),services=Json::array();
    entries(host->composed_rows(),state.at("rows"),rows,"",Json::object());
    Json projected=Json::array(),calls=Json::array();
    Names described;
    auto add=[&](const std::string& id,const Json& item,const std::string& status) {
        auto reason=item.value("error","");
        if (reason.empty() && item.contains("missing") && !item.at("missing").empty())
            reason="waiting for "+item.at("missing").dump();
        if (reason.empty() && status.starts_with("waiting")) reason=status;
        Json instance=nullptr;
        if (item.contains("scope") && !item.at("scope").empty()) {
            auto& scope=item.at("scope");
            instance=scope.at(scope.size()-1).at("id");
        }
        projected.push_back({{"id",item.value("row",id)},{"state",phase(status)},{"instance",instance},
            {"reason",reason.empty()?Json(nullptr):Json(reason)},{"generation",item.value("generation",Json(0))}});
        described.insert(id);
    };
    for (auto& row : rows) {
        auto& id=row.at("id").text();
        const auto& states=state.at("rows");
        if (states.contains(id)) add(id,states.at(id),states.at(id).at("state").text());
        else add(id,Json::object(),row.at("status").text());
    }
    for (auto& [id,item] : state.at("rows").items())
        if (!described.contains(id)) add(id,item,item.at("state").text());
    for (auto& request : pending) {
        auto elapsed=std::chrono::duration_cast<Delay>(Clock::now()-request.start);
        auto& current=state.at("services");
        calls.push_back({{"service",request.service},{"method",request.method},{"from","host"},
            {"to",optional(current,request.service)},{"elapsedMs",elapsed.count()}});
    }
    for (auto& [name,provider] : state.at("services").items())
        services.push_back({{"name",name},{"provider",provider}});
    for (auto& [name,pid] : state.at("runtimes").items())
        runtimes.push_back({{"name",name},{"pid",pid},{"reason",nullptr},{"state",pid.is_null()?"down":"running"}});
    if (!local.empty()) runtimes.push_back({{"name",local},{"anchor",local_anchor},{"pid",nullptr},{"reason",nullptr},
        {"state",state.at("connections").at(local).at("state")}});
    return {{"rows",projected},{"text",state.dump()},{"runtimes",runtimes},{"services",services},
            {"calls",calls},{"connections",state.at("connections")},{"lastReload",optional(state,"last_reload")}};
}
Json Application::diagnostics(const Json& p) const {
    auto info=host->inspect();
    auto& resources=info.at("resources");
    Json deps=Json::object();
    for (auto& [name,item] : info.at("graph").items()) deps[name]=item.value("requires",Json::array());
    Json obs=nullptr;
    if (p.value("includeObservability",false)) {
        const auto& snap=info.at("observability");
        obs={{"mode",snap.at("mode")},{"metricsCount",snap.at("rows").size()},
             {"samplesCount",snap.at("samples").size()},{"sitesCount",0},{"snapshot",snap}};
        if (p.value("includeSites",false)) {
            auto sites=host->observability_sites();
            obs["sitesCount"]=sites.size();
            obs["sites"]=std::move(sites);
        }
    }
    return {{"shuttingDown",closed},{"text",info.at("rows").dump()},{"pluginCount",info.at("rows").size()},
        {"bindingCount",info.at("services").size()},{"backlogCount",resources.at("wire_pending")},
        {"rowDependencies",deps},{"observability",obs},{"resources",resources}};
}
Json Application::operation(const std::string& op,const Json& p,const Token& token) {
    if (op=="host.status") return status();
    if (op=="host.diagnostics") return diagnostics(p);
    if (op=="host.entries") {
        Json out=Json::array();
        entries(host->composed_rows(),host->status().at("rows"),out,
                present(p,"id")?p.at("id").text():"",host->row_descriptions());
        return {{"entries",out}};
    }
    if (op=="host.waitReady") {
        auto deadline=until(option(p,"timeoutMs",UINT64_MAX));
        for (;;) {
            checkpoint();
            if (token && token->cancelled) throw Fault(1005,"wait cancelled");
            auto state=host->status();
            bool ready=local.empty() || state.at("connections").at(local).at("state")=="connected";
            for (auto& [key,pid] : state.at("runtimes").items()) if (pid.is_null()) ready=false;
            if (ready) return {{"ready",true}};
            if (Clock::now()>=deadline) throw Fault(4003,"runtimes did not become ready before timeout");
            step(2ms);
            if (depth<8) pump_job();
        }
    }
    if (op=="host.openChannel") return {{"channel",open(p,"application")}};
    if (op=="host.call") {
        auto name=p.at("service").text(),method=p.at("method").text();
        auto args=p.value("args",Json::array());
        if (!args.is_array()) invalid("expected arguments array");
        return {{"result",call(name,method,args,token)}};
    }
    if (op=="host.shutdown") {
        return stop(Delay(std::min<uint64_t>(option(p,"deadlineMs",10000),86400000)));
    }
    if (op=="host.check") {
        auto doc=host->document();
        doc["rows"]=p.at("rows");
        Json out=Json::array(),issues=Json::array();
        try {
            auto checked=host->check_document(doc,base);
            Json states=Json::object(),details=Json::object();
            for (auto& row : checked) {
                const auto& id=row.at("id").text();
                states[id]={{"state",row.at("missing").empty()?"ok":"pending"}};
                details[id]={{"warnings",row.at("warnings")},{"schema",row.value("config",Json(nullptr))}};
            }
            entries(doc.at("rows"),states,out,"",details);
        } catch (const std::exception& e) {issues.push_back(e.what());}
        return {{"rows",out},{"ok",issues.empty()},{"issues",issues}};
    }
    Json result;
    try {
        if (op=="host.reconcile") {
            auto old=host->status();
            if (present(p,"rows") && present(p,"layers")) invalid("choose rows or layers");
            if (present(p,"layers")) host->reconcile_layers(p.at("layers"),present(p,"editableLayer")?p.at("editableLayer").text():"");
            else host->reconcile_rows(p.value("rows",Json::array()),persist);
            result=report(host->status(),old);
        } else if (op=="host.edit") result=change(*host,p);
        else if (op=="host.reload") {
            auto old=host->status();
            if (persist) {
                std::ifstream input(config);
                if (!input || Json::parse(input)!=p.at("config")) invalid("reload needs the current on-disk document");
                host->load(config);
            } else host->load_document(p.at("config"),base);
            auto next=host->status();
            Json stopped=Json::array();
            for (auto& [name,pid] : old.at("runtimes").items())
                if (!next.at("runtimes").contains(name) || next.at("runtimes").at(name)!=pid) stopped.push_back(name);
            result={{"rows",next.at("rows").size()},{"stopped",stopped},{"warnings",next.value("warnings",Json::array())}};
        } else throw Fault(1001,"unknown operation "+op);
    } catch (const Fault&){throw;}
    catch (const std::exception& e) {
        announce({{"kind","kernel_error"},{"message",e.what()}});
        throw Fault(op=="host.edit"?2004:op=="host.reload"?2005:2003,e.what());
    }
    announce({{"kind","loader_changed"},{"detail",result}});
    return result;
}
Json request(uint64_t id,const std::string& op,Json p) {
    auto abort=token(p);
    if (op=="host.watch") throw Fault(1004,"host.watch requires a stream");
    if (op=="system.ping") {
        if (!p.empty()) invalid("unexpected system.ping parameters");
        return {{"abiVersion",RUTIS_ABI_VERSION},{"opsVersion",RUTIS_OPS_VERSION},{"manifestDigest",RUTIS_MANIFEST_DIGEST}};
    }
    if (op=="abort.create") return {{"abort",std::to_string(add(std::make_shared<Abort>()))}};
    if (op=="abort.cancel") {
        auto a=find<Abort>(id);
        return {{"cancelled",!a->cancelled.exchange(true)}};
    }
    if (op=="handle.drop") return {{"dropped",drop(number(p.at("target")))}};
    if (op.starts_with("channel.")) return channels(id,op,p);
    if (op=="host.start") return start(p);
    if (!op.starts_with("host.")) throw Fault(1001,"unknown operation "+op);
    return find<Application>(id)->run([&](Application& app){return app.operation(op,p,abort);},
        op=="host.status" || op=="host.entries" || op=="host.diagnostics");
}
} // namespace rutis::ffi
