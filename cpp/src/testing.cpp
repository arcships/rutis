#include "testing.hpp"
#include "loader.hpp"
#include "paths.hpp"
#include <algorithm>
#include <iostream>

namespace rutis::detail {
namespace {
constexpr auto usage="usage: rutis-host test <plugin> -- <runtime command...> <project>\n"
                     "       rutis-host test <plugin> --channel <channel>";

// Never open a project file for SDK tests. The single runtime supplies both
// the driver and the plugins under test, including any fake service rows.
struct Harness {
    explicit Harness(Host& host):host(host) {}
    Host& host;
    std::function<void()> publish;
    std::function<std::string(const std::string&,const std::string&)> waiting;
    Names loaded;
    std::string driver;
    // A test framework may ask us to load a fake while rows.load of its
    // driver is still unwinding. Never nest two configuration transactions.
    Json dispatch(Session& session,const std::string& method,const Json& args,bool busy) {
        if (!busy || method=="state" || method=="reported") return call(method,args);
        host.defer(session.deferred_work(args.dump().size(),[this,method,args] {return call(method,args);}));
        return nullptr;
    }
    std::map<std::string,Json> reports;
    bool contains(const std::string& id) const {return id=="test" || id==driver || loaded.contains(id);}
    std::string free_id(std::string base) const {
        auto at=base.find_last_of("/\\");
        if (at!=base.npos) {
            base=base.substr(at+1);
            base=base.substr(0,base.find('.'));
        }
        if (base.empty()) base="plugin";
        auto id=base;
        for (unsigned n=2;contains(id);++n) id=base+"-"+std::to_string(n);
        return id;
    }
    Json state(const std::string& id) const {
        auto rows=host.status().at("rows");
        if (!rows.contains(id)) throw std::runtime_error("no row "+id+" was loaded");
        auto& row=rows.at(id);
        if (row.at("state")=="running") return nullptr;
        std::string why=row.value("error","");
        if (why.empty() && row.contains("missing") && !row.at("missing").empty()) {
            why="waiting for ";
            bool first=true;
            for (auto& item : row.at("missing")) {
                if (!first) why+=", ";
                why+=waiting(id,item.text());
                first=false;
            }
        }
        if (why.empty()) why=row.at("state").text();
        return Json{{"line",id+": "+why}};
    }
    std::string load(const std::string& name,const Json& config,const Json& options) {
        if (name.empty()) throw std::runtime_error("load needs the name of a plugin");
        if (!options.is_object()) throw std::runtime_error("load options must be an object");
        for (auto& [key,_] : options.items()) if (key!="id" && key!="name" && key!="isolate")
            throw std::runtime_error("unknown load option: "+key);
        auto id=options.contains("id") ? options.at("id").text() : free_id(options.contains("name")?options.at("name").text():name);
        if (id.empty()) throw std::runtime_error("empty row id");
        if (contains(id)) throw std::runtime_error("a row "+id+" is loaded already");
        auto isolate=options.value("isolate",Json::object());
        for (auto& [key,value] : isolate.items()) if (value!=true && !value.is_string())
            throw std::runtime_error("isolate."+key+" must be true or a label, not "+value.dump());
        auto rows=host.document().at("rows");
        rows.push_back(Json{{"id",id},{"name","test:"+name},{"config",config},{"isolate",isolate}});
        // Reports remain readable after unload, but a new row may reuse the
        // same id. Clear before apply so its own startup reports survive.
        reports.erase(id);
        host.reconcile_rows(std::move(rows));
        loaded.insert(id);
        publish();
        return id;
    }
    Json call(const std::string& method,const Json& args) {
        auto id=args.at(0).text();
        if (method=="load")
            return load(id,args.size()>1?args.at(1):Json(nullptr),
                        args.size()>2 && !args.at(2).is_null()?args.at(2):Json::object());
        if (method=="reported") return reports.contains(id)?reports.at(id):Json::array();
        if (!loaded.contains(id)) throw std::runtime_error("no row "+id+" was loaded");
        if (method=="state") return state(id);
        auto rows=host.document().at("rows");
        for (auto it=rows.begin();it!=rows.end();++it) if (it->at("id")==id) {
            if (method=="update") (*it)["config"]=args.at(1);
            else if (method=="unload") rows.erase(it);
            else throw std::runtime_error("unknown test method: "+method);
            host.reconcile_rows(std::move(rows));
            if (method=="unload") loaded.erase(id);
            publish();
            return nullptr;
        }
        throw std::runtime_error("no row "+id+" was loaded");
    }
};
}

void TestDriver::run(Host& host,const std::vector<std::string>& args,const std::atomic_bool& stop) {
    bool given=args.size()==3 && args[1]=="--channel";
    if ((!given && (args.size()<4 || args[1]!="--")) || args.front().empty() || args.front().starts_with('-'))
        throw std::runtime_error(usage);
    auto& h=*host.impl_;
    h.registry.add("test",[](auto&,auto&,auto&) -> RuntimePlan {throw std::runtime_error("test runtime disconnected");});
    host.load_document(Json{{"rows",Json::array()}});
    auto harness=std::make_shared<Harness>(host);
    Json methods={{"load","async"},{"unload","async"},{"update","async"},{"state","async"},{"reported","async"}};
    host.register_service("rutis-host/test",{methods,[harness,&h](auto& op,auto& values) {
        return harness->dispatch(*h.project_state.supplied->session,op,values,h.project_state.changing);
    }});
    h.wire_state.refs.report=[&h,harness](auto session,auto& key,auto& message) {
        auto it=h.wire_state.live.find({session,key});
        if (it==h.wire_state.live.end()) return;
        auto& id=it->second.definition;
        auto& lines=harness->reports.try_emplace(id,Json::array()).first->second;
        if (lines.size()<4096) lines.push_back(message.starts_with("filter of ")?message:id+": "+message);
    };
    auto rt=std::make_shared<SuppliedRuntime>();
    rt->command.endpoint="test";
    rt->policy="exit";
    rt->version=++h.serial;
    try {
      if (given) {
        auto link=given_local(args.back(),h.project_state.policy.max_message);
        rt->session=&h.adopt(*rt,std::move(link),Clock::now()+30s);
      } else {
        rt->command.argv.assign(args.begin()+2,args.end()-1);
        rt->command.cwd=fs::current_path();
        rt->command.anchor=path_of(args.back());
        rt->session=&h.connect(*rt);
      }
    } catch (const std::exception& e) {
        throw std::runtime_error("test: "+(given?args.back():args.at(2))+": "+e.what());
    }
    h.project_state.supplied=rt;
    harness->publish=[&h,rt] {
        auto visible=h.core.publications();
        std::erase_if(visible,[&](auto& pair) {
            auto& [name,item]=pair;
            return item.owner==builtin || h.wire_state.slots.contains({rt->session,name});
        });
        auto& aliases=rt->aliases;
        for (auto it=aliases.begin();it!=aliases.end();) {
            auto found=visible.find(it->first);
            if (found!=visible.end() && found->second.generation==it->second.generation) {
                ++it;
                continue;
            }
            auto name=it->first;
            it=aliases.erase(it);
            rt->session->control("hosts.withdraw",Json::array({name}));
        }
        for (auto& [name,service] : visible) if (!aliases.contains(name)) {
            aliases.emplace(name,service);
            try {rt->session->control("hosts.provide",Json::array({name,service.methods,nullptr}));}
            catch (...) {aliases.erase(name);throw;}
        }
    };
    harness->waiting=[&h](auto& id,auto& service) {
        auto& sources=h.project_state.current.sources;
        auto row=sources.find(id);
        auto status=h.core.diagnostics();
        Json mine= row==sources.end()?Json::object():row->second.schema.value("provides",Json::object());
        for (auto& [peer,source] : sources) if (status.contains(peer) &&
            source.schema.value("provides",Json::object()).contains(service)) {
            for (auto& missing : status.at(peer).missing) if (mine.contains(missing))
                return service+" (row "+peer+" waits for "+missing+" too: they inject each other)";
        }
        return service+" (nothing provides it yet)";
    };
    auto driver=harness->load(args.front(),nullptr,Json::object());
    if (auto away=harness->state(driver); !away.is_null()) throw std::runtime_error(away.at("line").text());
    harness->loaded.erase(driver);
    harness->driver=driver;
    try {
        while (!stop.load()) {
            host.poll(20ms);
        }
    }
    catch (const RuntimeEnded& e) {
        if (std::string_view(e.what()).find("runtime disconnected")==std::string_view::npos) throw;
    }
}
} // namespace rutis::detail
