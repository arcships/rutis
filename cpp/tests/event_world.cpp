// In-process participant for the shared events.expected.json. The Python
// driver controls placement and assertions, never the result of a dispatch.
#include <rutis/host.hpp>
#include "../src/session.hpp"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <mutex>
#include <utility>
#include <stdexcept>

using namespace rutis;
using namespace std::chrono_literals;
namespace {
using Clock=std::chrono::steady_clock;
Json argument(Json item,const Json& upper) {
    if (item.is_object()) {
        if (item.size()==1) {
            auto key=item.items().begin()->first;
            if (key=="$callback" && item.at(key)=="upper") return upper;
            if (key.starts_with('$')) return Json::typed(key.substr(1),argument(item.at(key),upper));
        }
        for (auto& [field,value] : item.items()) value=argument(value,upper);
    } else if (item.is_array()) for (auto& value : item) value=argument(value,upper);
    return item;
}
std::string display(const Json& v){return v.is_string()?v.text():v.dump();}
struct City {std::string city;};
struct World {
    std::mutex mutex;
    Json on_start=nullptr;
    std::vector<std::pair<std::string,AsyncSink>> watchers;
    void resume() {
        std::erase_if(watchers,[this](auto& item) {
            auto& [label,sink]=item;
            if (!sink.cancelled() && !has(label)) return false;
            sink.finish(nullptr,{});
            return true;
        });
    }
    Json log=Json::array(),filters=Json::array();
    std::unique_ptr<Host> host;
    void add(const std::string& entry) {
        std::lock_guard lock(mutex);
        log.push_back(entry);
    }
    bool has(const std::string& name) {
        std::lock_guard lock(mutex);
        return std::find(log.begin(),log.end(),Json(name))!=log.end();
    }
    Json logger(const std::string& method,const Json& args) {
        auto& value=args.at(0);
        if (method=="add") {
            add(value.text());
            resume();
            if (on_start.is_object() && value==on_start.at("when")) {
                auto work=std::exchange(on_start,Json(nullptr));
                if (work.contains("rows"))
                    host->defer([this,work]{host->reconcile_rows(work.at("rows"));});
                else std::cout<<Json{{"started",value}}.dump()<<std::endl;
            }
        }
        else if (method=="filter") {
            add("filter:"+value.at("row").text());
            std::lock_guard lock(mutex);
            filters.push_back(value);
        } else {
            auto entry=value.text();
            if (method=="until") add("until:"+entry);
            auto end=Clock::now()+4s;
            while (!has(entry)) {
                if (Clock::now()>=end) throw std::runtime_error("missing event: "+entry);
                host->poll(2ms);
            }
        }
        return nullptr;
    }
    void participant(Context ctx,const Json& config) {
        auto label=config.at("label").text();
        if (config.contains("provides"))
            ctx.provide(config.at("provides").text(),{Json{{"ping","sync"}},[](auto&,auto&){return nullptr;}});
        if (!config.contains("name")) return;
        auto options=config.value("options",Json::object());
        auto kind=config.value("kind","async");
        ListenerOptions flags{options.value("prepend",false),options.value("global",false),kind=="async",kind=="sync"};
        ctx.listen(config.at("name").text(),[this,config,label](const Json& values,const EventNext& next)->Json {
            auto how=config.value("log",Json("label"));
            std::string entry=label;
            if (how=="arg") entry+=":"+display(values.at(0));
            if (how.is_array()) {
                bool first=true;
                for (auto& field : how) {
                    entry+=(first?":":",")+display(values.at(0).at(field.text()));
                    first=false;
                }
            }
            add(entry);
            auto& task=config.at("does");
            if (task.contains("returns")) return task.at("returns");
            if (task.contains("veto")) return task.at("veto");
            if (task.contains("echo")) {
                if (config.value("typed","")=="tuple") {
                    std::pair<std::string,int> pair{values.at(0).text(),values.at(1).get<int>()};
                    return Json::array({pair.first,pair.second});
                }
                if (config.value("typed","")=="struct") {
                    City city{values.at(0).at("city").text()};
                    return Json{{"city",city.city}};
                }
                return values.at(0);
            }
            if (task.contains("next")) {
                if (!next) throw RemoteError({{"name","WaterfallNext"},{"message","next is only available in a waterfall"}});
                auto tail=next();
                return task.at("next").text()+(tail.is_null()?"":display(tail));
            }
            throw std::runtime_error("unsupported native event action "+task.dump());
        },flags);
    }
    void start(const Json& req) {
        RuntimeRegistry registry;
        registry.add("fixture",[this](auto& entry,auto&,auto&) {
            RuntimePlan plan;
            plan.entry=entry;
            plan.instantiate=[this] {
                return NativeModule{Json{{"name","conformance-events"}},
                    [this](Context c,const Json& config){participant(c,config);}};
            };
            return plan;
        });
        for (auto& [prefix,adapter] : req.at("adapters").items()) {
            if (adapter.contains("command")) {
                registry.add(prefix,[adapter,prefix](const std::string& name,auto&,auto& base) {
                    RuntimeCommand cmd;
                    cmd.endpoint=prefix;
                    cmd.cwd=cmd.anchor=base;
                    cmd.argv=adapter.at("command").template get<std::vector<std::string>>();
                    return RuntimePlan{name,{cmd},{}};
                });
            } else {
                auto plan=registry.at(adapter.at("lang").text());
                registry.add(prefix,[plan,prefix,adapter](const std::string& name,auto&,auto& base) {
                    auto item=plan(name,adapter.at("settings"),base);
                    for (auto& cmd : item.candidates) cmd.endpoint=prefix;
                    return item;
                });
            }
        }
        host=std::make_unique<Host>(std::vector<Plugin>{},std::move(registry));
        RuntimePolicy policy;
        policy.share_loaded_sources=true;
        host->set_runtime_policy(policy);
        int scale=req.contains("timeScale") ? req.at("timeScale").get<int>() : 1;
        host->set_call_timeout(8s * std::clamp(scale,1,20));
        host->load_document(req.at("doc"));
        host->register_service("events-log",{
            Json{{"add","sync"},{"filter","sync"},{"until","sync"},{"wait","async"}},
            [this](auto& method,auto& args){return logger(method,args);},
            [this](auto& method,auto& args,AsyncSink sink) {
                if (method!="wait") throw std::runtime_error("only wait is asynchronous");
                watchers.emplace_back(args.at(0).text(),std::move(sink));
                resume();
            }});
    }
    Json command(const Json& req) {
        auto op=req.at("op").text();
        if (op=="start") start(req);
        else if (!host) throw std::runtime_error("world has not started");
        else if (op=="arm") on_start=req.at("trigger");
        else if (op=="gate") {
            if (req.at("open").get<bool>())
                host->register_service("case-gate",{Json{{"ready","sync"}},[](auto&,auto&){return true;}});
            else host->unregister_service("case-gate");
        }
        else if (op=="concurrent") {
            std::vector<std::shared_ptr<const Core::Call>> calls;
            for (auto& spec : req.at("specs")) {
                auto service="emitter-"+spec.value("row","e");
                calls.push_back(host->call_async(service,"dispatch_sync",Json::array({spec})));
            }
            // The owner has not pumped either inbound dispatch until both
            // synchronous emitters hold their respective Node event loops.
            if (host->inspect().at("resources").at("wire_calls").get<uint64_t>()!=calls.size())
                throw std::runtime_error("both emitters must be in flight");
            auto by=Clock::now()+5s;
            for (auto& call : calls) while (!call->done.load()) {
                if (Clock::now()>by) throw std::runtime_error("concurrent dispatch timed out");
                host->poll(1ms);
            }
            std::exception_ptr first;
            for (auto& call : calls) try { call->get(); }
            catch (...) { if (!first) first=std::current_exception(); }
            if (first) std::rethrow_exception(first);
        }
        else if (op=="rows") host->reconcile_rows(req.at("rows"));
        else if (op=="open") host->create_instance(req.at("group").text(),req.at("id").text(),req.value("parent",""));
        else if (op=="status") return host->status();
        else if (op=="inspect") return host->inspect();
        else if (op=="clear") {
            resume();
            if (!watchers.empty()) throw std::runtime_error("pending event observers");
            std::lock_guard lock(mutex);
            log=Json::array();
            filters=Json::array();
        } else if (op=="read") {
            auto end=Clock::now()+Millis(req.value("ms",Json(0)).get<int>());
            do {host->poll(1ms);} while (Clock::now()<end);
            std::lock_guard lock(mutex);
            return Json{{"log",log},{"filters",filters}};
        } else if (op=="call") {
            return host->with_callback([](auto& args) {
                auto s=args.at(0).text();
                for (auto& c : s) c=static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                return Json(s);
            },[&](auto& fn) -> Json {
                auto spec=argument(req.at("spec"),fn);
                if (spec.at("from")=="host")
                    return host->dispatch(spec.at("name").text(),spec.at("mode").text(),spec.at("args"));
                auto service="emitter-"+spec.value("row","e");
                auto method=spec.at("mode")=="bail"?req.value("sync","dispatch_sync"):std::string("dispatch");
                auto instance=req.value("instance","");
                if (!instance.empty()) return host->call_instance(instance,service,method,Json::array({spec}));
                return host->call(service,method,Json::array({spec}));
            });
        } else if (op=="stop") return host->shutdown_report(4s);
        else throw std::runtime_error("unknown operation "+op);
        return nullptr;
    }
};
}
int main() {
    World world;
    std::string line;
    while (std::getline(std::cin,line)) {
        try {
            auto result=world.command(Json::parse(line));
            auto reply=Json{{"ok",result}}.dump();
            std::cout<<reply<<std::endl;
        } catch (const RemoteError& e) {
            std::cout<<Json{{"error",e.error}}.dump()<<std::endl;
        } catch (const std::exception& e) {
            std::cout<<Json{{"error",{{"name","Error"},{"message",e.what()}}}}.dump()<<std::endl;
        }
    }
}
