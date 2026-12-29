#include "loader.hpp"
#include "dependencies.hpp"
#include "paths.hpp"
#include <iostream>
#include <algorithm>
#include <fstream>
#include <rutis/config.hpp>

namespace rutis {
namespace detail {
namespace {
// Conventional local development entry points. Do not edit or install the
// project. An explicit row name always wins over discovery.
std::string unquote(std::string s) {
    auto first=s.find_first_not_of(" \t\r\n\"'");
    if (first==s.npos) return {};
    return s.substr(first,s.find_last_not_of(" \t\r\n\"'")-first+1);
}
void development(const fs::path& dir, Json& doc) {
    auto py=dir/"pyproject.toml";
    auto js=dir/"package.json";
    std::string id, name;
    if (fs::exists(py)) {
        std::ifstream in(py);
        std::string section,line,module;
        while (std::getline(in,line)) {
            line=unquote(line.substr(0,line.find('#')));
            if (line.empty()) continue;
            if (line.front()=='[') { section=line; continue; }
            auto at=line.find('=');
            if (at==line.npos) continue;
            auto key=unquote(line.substr(0,at)), value=unquote(line.substr(at+1));
            if (section=="[project]" && key=="name") id=value;
            if (section=="[project.entry-points.\"rutis.plugins\"]" && (module.empty() || key==id))
                module=value.substr(0,value.find(':'));
        }
        if (module.empty()) {
            module=id;
            for (auto& ch : module) if (ch=='-') ch='_';
        }
        if (!module.empty()) name="py:"+module;
    } else if (fs::exists(js)) {
        auto pkg=Json::parse(std::ifstream(js));
        id=pkg.value("name","");
        auto entry=pkg.value("main","");
        if (entry.empty()) for (auto path : {"src/index.ts","src/index.mjs","src/index.js","index.mjs","index.js"})
            if (fs::is_regular_file(dir/path)) { entry=path; break; }
        if (!entry.empty()) {
            auto bun=fs::exists(dir/"bun.lock") || fs::exists(dir/"node_modules/@arcships/rutis-bun");
            name=std::string(bun ? "bun:" : "node:")+(entry.starts_with("./") ? entry : "./"+entry);
        }
    }
    if (name.empty() || id.empty()) return;
    if (!doc.contains("rows")) doc["rows"]=Json::array();
    for (auto& row : doc.at("rows")) if (row.at("id")==id) {
        if (!row.contains("name") && !row.value("group",false)) row["name"]=name;
        return;
    }
    if (doc.at("rows").empty()) doc.at("rows").push_back({{"id",id},{"name",name}});
}
}
Json read(const fs::path& file, const RuntimeRegistry& registry) {
    std::ifstream stream(file);
    bool dev=file.filename()=="rutis.dev.json";
    if (!stream && (!dev || fs::exists(file))) throw std::runtime_error("cannot open " + utf8(file));
    auto doc = stream ? Json::parse(stream) : Json::object();
    if (dev && doc.is_object()) development(file.parent_path(),doc);
    if (!stream && !doc.contains("rows")) throw std::runtime_error("no project entry point: " + utf8(file));
    if (!doc.is_object()) throw std::runtime_error("expected a rutis.json object");
    if (doc.contains("format") && doc["format"] != 1)
        throw std::runtime_error("this file is format " + doc["format"].dump() +
                                 ", this rutis-host reads up to 1: upgrade rutis-host");
    for (auto& [field, value] : doc.items()) {
        static const Names allowed{"format","runtimes","rows","installed","events","id","listen","observability"};
        if (!allowed.contains(field)) throw std::runtime_error("unsupported host field: " + field);
    }
    auto events = doc.value("events",Json::object());
    if (!events.is_object()) throw std::runtime_error("events must be an object");
    for (auto& [name,rule] : events.items()) {
        if (name.empty() || name.starts_with("rutis/") || name.starts_with("internal/"))
            throw std::runtime_error("reserved event: " + name);
        static const Names modes{"emit","serial","parallel","bail","waterfall"};
        if (!rule.is_object() || !modes.contains(rule.value("mode","")))
            throw std::runtime_error("invalid event mode: " + name);
        auto policy = rule.value("on_mismatch","warn");
        if (policy!="warn" && policy!="error") throw std::runtime_error("invalid event policy: " + name);
        for (auto& [key,v] : rule.items()) if (key!="mode" && key!="on_mismatch")
            throw std::runtime_error("invalid event field: " + key);
    }
    auto obs=doc.value("observability",Json::object());
    if (!obs.is_object()) throw std::runtime_error("observability must be an object");
    auto mode=obs.value("mode","off");
    if (mode!="off" && mode!="metrics" && mode!="sampled")
        throw std::runtime_error("invalid observability mode");
    auto listen=doc.value("listen",Json::array());
    if (!listen.is_array()) throw std::runtime_error("listen must be an array");
    Names listeners;
    for (auto& item : listen) {
        auto name=item.at("name").text();
        if (name.empty() || !listeners.insert(name).second || item.at("address").text().find(':')==name.npos)
            throw std::runtime_error("invalid listener: " + name);
    }
    auto endpoint = doc.value("id","host");
    if (endpoint.empty() || endpoint.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=endpoint.npos)
        throw std::runtime_error("invalid host endpoint id");
    if (doc.contains("runtimes")) {
        if (!doc["runtimes"].is_object()) throw std::runtime_error("runtimes must be an object");
        for (auto& [name, settings] : doc["runtimes"].items()) {
            registry.at(name);
            if (!settings.is_object())
                throw std::runtime_error("invalid runtime: " + name);
            auto policy=settings.value("restart","no");
            if (policy!="no" && policy!="exit" && policy!="on-failure")
                throw std::runtime_error("invalid restart policy for " + name);
        }
    }
    return doc;
}

// Validate definitions once, even for disabled rows and dormant templates.
void validate_rows(const Json& rows, Names& ids, std::map<std::string,Names>& warnings) {
    if (!rows.is_array()) throw std::runtime_error("rows must be an array");
    for (auto& row : rows) {
        auto id=row.at("id").text();
        valid(id);
        if (!ids.insert(id).second) throw std::runtime_error("duplicate row: " + id);
        static const Names fields{"id","name","config","disabled","group","instanced","inject","isolate"};
        for (auto& [key,value] : row.items()) if (!fields.contains(key)) {
            auto message = "unknown row field: " + key;
            warnings[id].insert(message);
            std::cerr << id << ": " << message << '\n';
        }
        row.value("disabled",false);
        for (auto& name : row.value("inject",Names{})) valid(name);
        if (row.contains("isolate")) {
            if (!row.at("isolate").is_object()) throw std::runtime_error("expected isolate object");
            for (auto& [name,value] : row.at("isolate").items()) {
                valid(name);
                if (value!=true && value!=false) valid(value.text());
            }
        }
        if (row.value("group",false)) {
            validate_rows(row.at("config"),ids,warnings);
        } else {
            if (row.value("instanced",false)) throw std::runtime_error("instanced requires a group: " + id);
            valid(row.at("name").text());
        }
    }
}
} // namespace detail

void detail::bind_runtime(Plugin& p,const Runtime& rt,const std::string& identity) {
    p.host_adapter=!rt.module;
    if (rt.module) {
        p.apply=rt.module->apply;
        p.state_family=identity;
        p.state_version=rt.module->state_version;
    }
}

Source Host::Impl::describe(const std::string& name, const std::string& id, const Json& settings,
        const fs::path& base, const std::string& lang, const std::string& entry,
        const std::string& host, bool refresh, std::map<std::string,std::shared_ptr<Runtime>>& candidates) {
    auto identity = Json::array({utf8(base),host,name,settings}).dump();
    auto old = project_state.current.sources.find(id);
    if (!refresh && old!=project_state.current.sources.end() && old->second.identity==identity &&
        (old->second.runtime->module || old->second.runtime->session)) return old->second;

    auto plan = registry.at(lang)(entry,settings,base);
    Source selected{identity,plan.entry,{},std::move(plan.sources),{}};
    if (plan.instantiate) {
        if (!plan.candidates.empty()) throw std::runtime_error("ambiguous runtime plan");
        auto& rt=candidates[identity];
        if (!rt) {
            auto definition=std::make_shared<NativeModule>(plan.instantiate());
            if (!definition->apply || !definition->schema.is_object())
                throw std::runtime_error("invalid native module: "+name);
            rt=std::make_shared<Runtime>();
            rt->module=std::move(definition);
            rt->version=++serial;
        }
        selected.runtime=rt;
        selected.schema=rt->module->schema;
        return selected;
    }
    std::string last;
    for (auto& cmd : plan.candidates) {
        cmd.host = host;
        if (cmd.endpoint.empty() || cmd.argv.empty()) throw std::runtime_error("invalid runtime command: " + lang);
        if (cmd.host == cmd.endpoint) throw std::runtime_error("runtime and host have the same endpoint id");
        auto signature = Json::array({lang,cmd.endpoint,cmd.argv,utf8(cmd.cwd),utf8(cmd.anchor),cmd.python_path}).dump();
        // Never ask an active module to re-import its source. Only candidates
        // within this request may share a new process.
        auto& rt = candidates[signature];
        if (!rt) {
            rt = std::make_shared<Runtime>();
            rt->command = cmd;
            rt->version = ++serial;
            rt->policy = settings.value("restart","no");
            rt->session = &connect(*rt);
        }
        try {
            auto schema = rt->session->control("rows.schema", Json::array({plan.entry}));
            if (selected.runtime) throw std::runtime_error("ambiguous binary for " + name);
            selected.runtime = rt;
            selected.schema = std::move(schema);
        } catch (const RemoteError& e) { last=e.what(); }
    }
    if (!selected.runtime) throw std::runtime_error(id + ": no plugin " + name + " here: " + last);
    return selected;
}
Desired Host::Impl::prepare(const fs::path& file, const Names& refresh, const Json& doc) {
    auto base = full_path(file).parent_path();
    auto runtimes = doc.value("runtimes",Json::object());
    Desired next;
    next.file = file;
    next.document = doc;
    next.events = doc.value("events",Json::object());
    next.metrics = doc.value("observability",Json::object()).value("mode","off")!="off";
    next.plugins = native;
    Names ids;
    for (auto& spec : native) ids.insert(spec.id);
    Json roots=Json::array();
    for (auto& layer : project_state.layers) {
        auto lower=read(layer,registry);
        for (auto& [name,value] : lower.items()) if (name!="rows" && name!="format")
            throw std::runtime_error("row layers only accept format and rows");
        for (auto& row : lower.at("rows")) roots.push_back(row);
    }
    auto editable=doc.value("rows",Json::array());
    if (!editable.is_array()) throw std::runtime_error("rows must be an array");
    for (auto& row : editable) roots.push_back(row);
    std::map<std::string,Names> warnings;
    validate_rows(roots,ids,warnings);
    configure(next,roots);
    std::vector<std::shared_ptr<Descriptor>> descriptors;
    std::map<std::string,std::shared_ptr<Runtime>> candidates;
    Names refreshed;
    std::function<void(const Json&, Labels, Json)> visit;
    visit = [&](const Json& rows, Labels inherited, Json scope) {
        if (!rows.is_array()) throw std::runtime_error("rows must be an array");
        for (auto& row : rows) {
            if (!row.is_object()) throw std::runtime_error("expected row object");
            auto definition = row.at("id").text();
            auto parent = scope.empty() ? std::string() : scope.at(scope.size()-1).at("id").text();
            auto id = parent.empty() ? definition : parent + "/" + definition;
            if (row.value("disabled",false)) continue;
            auto labels = inherited;
            if (row.contains("isolate")) {
                for (auto& [name,v] : row.at("isolate").items()) {
                    if (v == true) labels[name] = "\2" + id;
                    else if (v == false) labels.erase(name);
                    else labels[name] = v.get<std::string>();
                }
            }
            if (row.value("group",false)) {
                if (row.value("instanced",false)) {
                    for (auto& [key,item] : project_state.instances) {
                        if (item.group!=definition || item.parent!=parent) continue;
                        auto nested=scope;
                        nested.push_back({{"id",key},{"group",definition}});
                        next.instances.insert(key);
                        next.scopes[key]={};
                        visit(row.at("config"),labels,nested);
                    }
                } else visit(row.at("config"),labels,scope);
                continue;
            }
            auto name = row.at("name").get<std::string>();
            auto entry = name;
            std::string lang = "node";
            auto colon = name.find(':');
            if (colon != std::string::npos && !name.starts_with("file:") && !rooted(path_of(name))) {
                lang = name.substr(0,colon);
                entry = name.substr(colon+1);
            }
            if (next.routes.contains(definition) || next.routes.contains(lang)) {
                if (refresh.contains(id)) refreshed.insert(id);
                if (refresh.contains(definition)) refreshed.insert(definition);
                bool route=next.routes.contains(definition);
                if (!route) {
                    if (next.routes.at(lang).address.empty() || entry.empty())
                        throw std::runtime_error("remote rows need a dial connection: "+id);
                    next.remote.push_back({id,lang,entry,row,scope,labels});
                }
                // Preserve the descriptor/report indices used by instance scope resolution.
                descriptors.push_back(nullptr);
                next.plugins.push_back(Plugin{id,"connection",{},[](Context,const Json&){},Json::object(),{},labels,Json::object(),true});
                next.plugins.back().host_adapter=true;
                next.report.push_back({{"id",id},{"name",name},{"entry",entry},{"schema",Json::object()},
                    {"inject",row.value("inject",Names{})},{"provides",Json::object()},{"optional",Json::array()},
                    {"isolate",labels},{"config",nullptr},{"announces",true},{"warnings",Json::array()}});
                continue;
            }
            if (name.starts_with("rutis-host/")) throw std::runtime_error("unsupported host plugin: " + name);
            auto settings = runtimes.value(lang,Json::object());
            if (refresh.contains(id)) refreshed.insert(id);
            if (refresh.contains(definition)) refreshed.insert(definition);
            auto source = describe(name,id,settings,base,lang,entry,doc.value("id","host"),
                                   refresh.contains(id) || refresh.contains(definition),candidates);
            if (!source.runtime->module) {
                auto& process=next.processes[source.runtime->version];
                if (!process) {
                    // Proposed membership must not change the running generation.
                    process=std::make_shared<Runtime>(*source.runtime);
                    process->rows.clear();
                }
                process->rows.insert(id);
                source.runtime=process;
                next.sessions.insert(process->session);
            }
            auto& process=source.runtime;
            entry = source.entry;
            auto& schema = source.schema;
            auto inject = schema.value("inject",Names{});
            auto wire = inject;
            for (auto& n : row.value("inject",Names{})) {
                wire.insert(n);
                if (!project_state.local_services.contains(n)) inject.insert(n);
            }
            auto exports = schema.value("provides",Json::object());
            auto checked = check_config(schema.value("config",Json(nullptr)),row.value("config",Json(nullptr)));
            if (!checked.errors.empty()) throw std::runtime_error(id + ": " + checked.errors.front());
            for (auto& w : checked.warnings) std::cerr << id << ": " << w << '\n';
            for (auto& message : warnings[definition]) checked.warnings.push_back(message);
            auto revision = Json::array({process->version,entry,scope,wire}).dump();
            auto descriptor=std::make_shared<Descriptor>(Descriptor{process,entry,schema,scope,labels,inject,wire,definition});
            descriptors.push_back(descriptor);
            if (!parent.empty()) for (auto& [service,methods] : exports.items())
                if (!labels.contains(service)) next.scopes[parent][service]="\3"+parent;
            Plugin plugin{id,revision,inject,[this,descriptor](Context ctx, const Json& config) {
                apply(*descriptor,ctx,config);
            }, checked.config,schema.value("optional",Names{}),labels,exports,schema.value("announces",false)};
            bind_runtime(plugin,*process,source.identity);
            if (plugin.host_adapter) plugin.observe=[this,definition,name,scope](const Diagnostic& d) {
                if (bus.listeners.empty() || d.state==State::stopping) return;
                const char* state=d.state==State::running ? "running" : d.state==State::disposed ? "stopped"
                                 : d.state==State::failed ? "failed" : "pending";
                bus.changes.push_back({{"row",definition},{"plugin",name},{"scope",scope},{"state",state},
                                   {"error",d.error.empty() ? Json(nullptr) : Json(d.error)}});
            };
            next.plugins.push_back(std::move(plugin));
            next.report.push_back({{"id",id},{"name",name},{"entry",entry},{"schema",schema},{"inject",inject},{"provides",exports},
                {"optional",schema.value("optional",Names{})},{"isolate",labels},
                {"config",schema.value("config",Json(nullptr))},{"announces",schema.value("announces",false)},
                {"warnings",checked.warnings}});
            next.sources.emplace(id,std::move(source));
        }
    };
    visit(roots,{},Json::array());
    // Resolve the closest enclosing provider independently of row order.
    for (auto& [id,labels] : next.scopes) {
        auto parent=project_state.instances.at(id).parent;
        while (!parent.empty()) {
            auto& outer=next.scopes.at(parent);
            labels.insert(outer.begin(),outer.end());
            parent=project_state.instances.at(parent).parent;
        }
    }
    for (size_t i=0;i<descriptors.size();++i) {
        if (!descriptors[i]) continue;
        auto& d=*descriptors[i];
        if (d.scope.empty()) continue;
        auto& labels=next.scopes.at(d.scope.at(d.scope.size()-1).at("id").text());
        d.isolate.insert(labels.begin(),labels.end());
        next.plugins.at(i+native.size()).isolate=d.isolate;
        next.report.at(i)["isolate"]=d.isolate;
    }
    for (auto& id : refresh)
        if (!refreshed.contains(id)) throw std::runtime_error("no enabled row: " + id);
    auto diagnostics = analyze(next.plugins);
    for (auto& p : native) if (p.id!=builtin) {
        next.report.push_back({{"id",p.id},{"name","native:"+p.id},{"inject",p.inject},{"provides",p.provides},
            {"optional",p.optional},{"isolate",p.isolate},{"announces",p.announces || p.provides.is_null()},{"config",nullptr},{"warnings",Json::array()}});
    }
    for (auto& r : next.report) {
        auto& d = diagnostics.at(r.at("id").get<std::string>());
        r["missing"] = d.missing;
        r["blocked"] = d.blocked;
        r["dynamic"] = d.dynamic;
    }
    if (!next.remote.empty()) {
        Names deferred;
        for (auto& item : next.remote) deferred.insert(item.id);
        std::erase_if(next.plugins,[&](const Plugin& p){return deferred.contains(p.id);});
    }
    return next;
}
} // namespace rutis
