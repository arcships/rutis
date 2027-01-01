#include "loader.hpp"
#include "reload.hpp"
#include "dependencies.hpp"
#include "paths.hpp"
#include <iostream>
#include <algorithm>
#include <rutis/config.hpp>

namespace rutis {
namespace detail {


// Validate definitions once, even for disabled rows and dormant templates.
bool expression(const Json& node) {
    return node.is_object() && node.size()==1 && node.contains("__jsExpr") && node.at("__jsExpr").is_string();
}
Json evaluate(Json value,const Host::Evaluation& scope,const Host::Evaluator& custom) {
    if (expression(value)) {
        auto source=value.at("__jsExpr").text();
        if (source.starts_with("with.")) {
            Json current=scope.with;
            for (size_t pos=5;pos<source.size();) {
                auto end=source.find('.',pos);
                auto part=source.substr(pos,end-pos);
                if (!current.is_object() || part.empty() || !current.contains(part))
                    throw std::runtime_error(scope.row+": unknown instance value: "+source);
                auto child=current.at(part);
                current=std::move(child);
                if (end==source.npos) return current;
                pos=end+1;
            }
            throw std::runtime_error(scope.row+": invalid instance expression: "+source);
        }
        if (!custom) throw std::runtime_error(scope.row+": expression requires a registered evaluator");
        return custom(source,scope);
    }
    if (value.is_array()) for (auto& child : value) child=evaluate(child,scope,custom);
    if (value.is_object()) for (auto& [key,child] : value.items()) child=evaluate(child,scope,custom);
    return value;
}
Json validate_rows(const Json& rows, Names& ids, std::map<std::string,Names>& warnings,
                   Desired& next,const std::string& path,bool strict_ids,bool strict_fields) {
    if (!rows.is_array()) throw std::runtime_error("rows must be an array");
    Json result=Json::array();
    size_t i=0;
    for (auto row : rows) {
        auto at=path+"["+std::to_string(i++)+"]";
        if (!row.is_object()) throw std::runtime_error(at+": expected row object");
        auto id=row.contains("id") && row.at("id").is_string() ? row.at("id").text() : std::string();
        if (id.empty() || !ids.insert(id).second) {
            auto error=at+": "+(id.empty() ? "missing id" : "duplicate row: "+id)+", assign a unique string id";
            if (strict_ids) throw std::runtime_error(error);
            next.warnings.push_back(error);
            next.ambiguous=error;
            std::cerr<<"rutis-host: warning: "<<error<<", skipping this row\n";
            continue;
        }
        valid(id);
        static const Names fields{"id","name","config","disabled","group","instanced","inject","isolate","with"};
        for (auto& [key,value] : row.items()) if (!fields.contains(key)) {
            auto message = at+": unknown row field: " + key;
            if (strict_fields) throw std::runtime_error(message);
            next.warnings.push_back(message);
            warnings[id].insert(message);
            std::cerr << id << ": " << message << '\n';
        }
        row.value("disabled",false);
        if (row.contains("with") && (!row.value("group",false) || !row.at("with").is_object()))
            throw std::runtime_error(id+": with requires a group and an object");
        if (row.contains("inject")) {
            if (!row.at("inject").is_array()) throw std::runtime_error(id+": expected inject array");
            for (auto& name : row.at("inject")) if (!expression(name)) valid(name.text());
        }
        if (row.contains("isolate")) {
            if (!row.at("isolate").is_object()) throw std::runtime_error("expected isolate object");
            for (auto& [name,value] : row.at("isolate").items()) {
                valid(name);
                if (value!=true && value!=false && !expression(value)) valid(value.text());
            }
        }
        if (row.value("group",false)) {
            row["config"]=validate_rows(row.at("config"),ids,warnings,next,at+".config",strict_ids,strict_fields);
        } else {
            if (row.value("instanced",false)) throw std::runtime_error("instanced requires a group: " + id);
            valid(row.at("name").text());
        }
        result.push_back(std::move(row));
    }
    return result;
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
        const std::string& host, bool refresh, Candidates& candidates) {
    auto identity = Json::array({utf8(base),host,name,settings}).dump();
    if (lang=="go" || lang=="swift") {
        discover(candidates,lang,settings,base,host,refresh);
        auto found=candidates.entries.find(lang+":"+entry);
        if (found==candidates.entries.end()) throw std::runtime_error(id+": no plugin "+name+" in configured "+lang+" binaries");
        auto rt=found->second;
        if (project_state.policy.per_row) {
            auto prior=project_state.current.sources.find(id);
            if (!refresh && prior!=project_state.current.sources.end() && prior->second.identity==identity &&
                prior->second.runtime->binary && prior->second.runtime->binary->stamp==rt->binary->stamp)
                rt=prior->second.runtime;
            else {
                rt=std::make_shared<Runtime>(*rt);
                rt->version=++serial;
                rt->dormant=true;
                rt->session=nullptr;
                rt->pid=0;
                rt->rows.clear();
            }
        }
        if (checking || id.empty() || (project_state.policy.per_row && rt->binary->eager)) activate(*rt);
        return Source{identity,entry,rt->binary->plugins.at(entry),{path_of(rt->command.argv.front())},rt};
    }
    auto old = project_state.current.sources.find(id);
    if (!refresh && old!=project_state.current.sources.end() && old->second.identity==identity &&
        (old->second.runtime->module || old->second.runtime->session)) return old->second;

    if (project_state.policy.share_loaded_sources && !project_state.policy.per_row &&
        !refresh && old==project_state.current.sources.end()) {
        for (auto& [other,source] : project_state.current.sources)
            if (source.identity==identity && source.runtime->session && !source.runtime->module &&
                source.runtime->session->fault.empty()) return source;
    }
    if (auto rt=project_state.supplied; rt && rt->command.endpoint==lang) {
        if (!rt->session || !rt->session->fault.empty()) throw std::runtime_error("supplied runtime disconnected");
        auto schema=rt->session->control("rows.schema",Json::array({entry}));
        return Source{identity,entry,std::move(schema),{},rt};
    }
    auto plan = registry.at(lang)(entry,settings,base);
    Source selected{identity,plan.entry,{},std::move(plan.sources),{}};
    if (plan.instantiate || plan.instantiate_grouped) {
        if (!plan.candidates.empty() || (plan.instantiate && plan.instantiate_grouped) ||
            (plan.instantiate_grouped && plan.execution_group.empty()))
            throw std::runtime_error("ambiguous runtime plan");
        auto& rt=candidates.runtimes[identity];
        if (!rt) {
            auto definition=std::make_shared<NativeModule>(plan.instantiate
                ? plan.instantiate()
                : plan.instantiate_grouped(candidates.groups[{lang,plan.execution_group}]));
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
        if (project_state.policy.per_row) signature=Json::array({signature,id.empty()?entry:id}).dump();
        auto& rt = candidates.runtimes[signature];
        if (!rt) {
            rt = std::make_shared<Runtime>();
            rt->command = cmd;
            rt->version = ++serial;
            rt->policy = settings.value("restart","no");
            try { rt->session = &connect(*rt); }
            catch (const std::exception& e) {
                rt.reset();
                if (wire_state.refs.stopping.load() || project_state.policy.prepare_launch) throw;
                throw StartupFailed(e.what());
            }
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
Desired Host::Impl::prepare(const fs::path& file, const Names& refresh, const Json& doc,bool strict_ids,bool strict_fields) {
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
    auto roots=doc.value("rows",Json::array());
    if (!project_state.layers.empty() || !project_state.memory_layers.empty()) {
        next.layers=project_state.memory_layers.empty() ? read_layers(project_state.layers) : project_state.memory_layers;
        if (strict_ids && !checking && next.layers!=project_state.current.layers)
            throw std::runtime_error("read-only configuration changed, reload it first");
        auto all=next.layers;
        Json append={{"insert",roots}};
        all.push_back({{"name",utf8(file)},{"patches",Json::array({append})}});
        auto composed=compose_patches(all);
        for (auto& item : composed.at("warnings")) {
            auto note=item.at("layer").text()+"["+item.at("index").dump()+"]: "+item.at("message").text();
            if (strict_ids) throw std::runtime_error(note);
            next.warnings.push_back(note);
            std::cerr<<"rutis-host: warning: "<<note<<'\n';
        }
        next.origins=std::move(composed.at("origins"));
        for (auto& origin : next.origins) {
            auto index=origin.at("layer").get<uint64_t>();
            origin["file"]=all.at(index).at("name");
            origin["editable"]=index==next.layers.size() && !origin.at("replaced").get<bool>();
        }
        roots=std::move(composed.at("rows"));
    }
    validate_names(roots);
    std::map<std::string,Names> warnings;
    roots=validate_rows(roots,ids,warnings,next,utf8(file)+": rows",
        strict_ids || !next.layers.empty() || native.size()>1,strict_fields);
    configure(next,roots);
    for (auto& route : nodes.reserved) {
        if (ids.contains(route) || next.routes.contains(route)) throw std::runtime_error("duplicate channel route: "+route);
        next.routes[route].custom=true;
    }
    std::vector<std::shared_ptr<Descriptor>> descriptors;
    Candidates candidates;
    for (auto& [lang,settings] : runtimes.items()) if (lang=="go" || lang=="swift") {
        bool refresh_binary=false;
        for (auto& [row,src] : project_state.current.sources) if (src.runtime->binary &&
                src.runtime->binary->language==lang && refresh.contains(row)) refresh_binary=true;
        if (refresh_binary || settings.value("start","on-demand")=="eager")
            discover(candidates,lang,settings,base,doc.value("id","host"),refresh_binary);
    }
    Names refreshed;
    std::map<std::string,std::pair<std::string,std::string>> declarations;
    std::map<std::string,std::string> missing_defaults;
    std::function<void(const Json&, Labels, Json,Json)> visit;
    visit = [&](const Json& rows, Labels inherited, Json scope,Json values) {
        if (!rows.is_array()) throw std::runtime_error("rows must be an array");
        for (auto row : rows) {
            if (!row.is_object()) throw std::runtime_error("expected row object");
            auto definition = row.at("id").text();
            auto parent = scope.empty() ? std::string() : scope.at(scope.size()-1).at("id").text();
            auto id = parent.empty() ? definition : parent + "/" + definition;
            if (row.value("disabled",false)) continue;
            Host::Evaluation context{id,scope,values};
            auto eval=[&](const Json& node) {return evaluate(node,context,project_state.evaluator);};
            auto labels = inherited;
            for (auto field : {"inject","isolate"}) if (row.contains(field)) row[field]=eval(row.at(field));
            if (!row.value("group",false) && row.contains("config")) row["config"]=eval(row.at("config"));
            if (row.contains("isolate")) {
                for (auto& [name,v] : row.at("isolate").items()) {
                    if (v == true) labels[name] = "\2" + id;
                    else if (v == false) labels.erase(name);
                    else labels[name] = v.get<std::string>();
                }
            }
            if (row.value("group",false)) {
                auto defaults=values;
                if (row.contains("with")) {
                    auto params=eval(row.at("with"));
                    for (auto& [field,value] : params.items()) defaults[field]=value;
                }
                if (row.value("instanced",false)) {
                    for (auto& [key,item] : project_state.instances) {
                        if (item.group!=definition || item.parent!=parent) continue;
                        auto nested=scope;
                        nested.push_back({{"id",key},{"group",definition}});
                        next.instances.insert(key);
                        next.scopes[key]={};
                        auto params=defaults;
                        for (auto& [field,value] : item.with.items()) params[field]=value;
                        visit(row.at("config"),labels,nested,params);
                    }
                } else visit(row.at("config"),labels,scope,defaults);
                continue;
            }
            auto name = row.at("name").get<std::string>();
            next.placements.emplace(id,Desired::Placement{definition,name,scope});
            auto entry = name;
            std::string lang = "node";
            auto colon = name.find(':');
            if (colon != std::string::npos && !name.starts_with("file:") && !rooted(path_of(name))) {
                lang = name.substr(0,colon);
                entry = name.substr(colon+1);
            } else if (!nodes.npm_default.empty() && !name.starts_with("rutis-host/")) {
                lang=nodes.npm_default;
            }
            bool bridge=next.routes.contains(definition) && !next.routes.at(definition).custom;
            bool forward=colon!=std::string::npos && ids.contains(lang) && !registry.contains(lang);
            if (bridge || next.routes.contains(lang) || forward) {
                if (refresh.contains(id)) refreshed.insert(id);
                if (refresh.contains(definition)) refreshed.insert(definition);
                if (!bridge) {
                    if ((next.routes.contains(lang) && !next.routes.at(lang).listener.empty()) || entry.empty())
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
            if (name=="rutis-bridge/peer") throw std::runtime_error(id+
                " (rutis-bridge/peer): no plugin named \"rutis-bridge/peer\", migrate to rutis-host/dial or rutis-host/listen");
            if (name.starts_with("rutis-host/")) throw std::runtime_error("unsupported host plugin: " + name);
            auto settings = runtimes.value(lang,Json::object());
            if (refresh.contains(id)) refreshed.insert(id);
            if (refresh.contains(definition)) refreshed.insert(definition);
            Source source;
            try {
                if (missing_defaults.contains(lang)) throw StartupFailed(missing_defaults.at(lang));
                source=describe(name,id,settings,base,lang,entry,doc.value("id","host"),
                                refresh.contains(id) || refresh.contains(definition),candidates);
            } catch (const StartupFailed& error) {
                if (checking || runtimes.contains(lang) ||
                    (lang!="py" && lang!="node" && lang!="bun")) throw;
                auto cause="implicit "+lang+" runtime failed to start: "+error.what()+
                    ". Install it or configure runtimes."+lang;
                if (missing_defaults.emplace(lang,error.what()).second) {
                    next.warnings.push_back(cause);
                    std::cerr<<"rutis-host: warning: "<<cause<<'\n';
                }
                descriptors.push_back(nullptr);
                Plugin refused{id,"unavailable:"+name,{},[cause](Context,const Json&) {
                    throw RowRefused(cause);
                },Json::object(),{},labels,Json::object()};
                refused.definition=definition;
                refused.plugin_name=name;
                refused.scope=scope;
                next.plugins.push_back(std::move(refused));
                next.report.push_back({{"id",id},{"name",name},{"entry",entry},{"schema",Json::object()},
                    {"inject",Json::array()},{"provides",Json::object()},{"optional",Json::array()},
                    {"isolate",labels},{"config",nullptr},{"announces",false},{"warnings",Json::array({cause})}});
                continue;
            }
            if (!source.runtime->module) {
                auto& process=next.processes[source.runtime->version];
                if (!process) {
                    // Proposed membership must not change the running generation.
                    process=std::make_shared<Runtime>(*source.runtime);
                    process->rows.clear();
                }
                process->rows.insert(id);
                source.runtime=process;
                if (process->session) next.sessions.insert(process->session);
            }
            auto& process=source.runtime;
            entry = source.entry;
            auto& schema = source.schema;
            auto inject = schema.value("inject",Names{});
            for (auto& optional : schema.value("optional",Names{}))
                if (inject.contains(optional))
                    throw std::runtime_error(id+": "+optional+" is in both inject and optional; keep it in one");
            // rows.load carries only the row's extra names. The SDK owns
            // the plugin declaration and adds it to those permissions.
            auto wire = row.value("inject",Names{});
            for (auto& n : wire) {
                if (!project_state.local_services.contains(n)) inject.insert(n);
            }
            if (inject.contains("rutis/sessions") && scope.empty() && !registry.contains(definition))
                next.routes[definition].custom=true;
            auto exports = schema.value("provides",Json::object());
            auto checked = check_config(schema.value("config",Json(nullptr)),row.value("config",Json(nullptr)));
            if (!checked.errors.empty()) {
                // Only annotate a committed row. The candidate stays private.
                // A successful apply replaces this map.
                auto& active=project_state.current;
                if (!checking && active.placements.contains(id))
                    active.rejected[id]=checked.errors.front();
                throw std::runtime_error(id + ": " + checked.errors.front());
            }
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
            plugin.definition=definition;
            plugin.plugin_name=name;
            plugin.scope=scope;
            bind_runtime(plugin,*process,source.identity);
            auto declared=schema.value("events",Json::object());
            if (!declared.is_object()) throw std::runtime_error(id+": invalid event declarations");
            for (auto& [event,mode] : declared.items()) {
                static const Names modes{"emit","serial","parallel","bail","waterfall"};
                if (event.empty() || event.starts_with("internal/") || event.starts_with("rutis/") ||
                    !mode.is_string() || !modes.contains(mode.text()))
                    throw std::runtime_error(id+": invalid event declaration: "+event);
                if (next.events.contains(event)) {
                    auto& rule=next.events.at(event);
                    if (rule.at("mode")!=mode) {
                        auto message="event "+event+" declares "+mode.text()+", catalog expects "+rule.at("mode").text();
                        if (rule.value("on_mismatch","warn")=="error") throw std::runtime_error(id+": "+message);
                        checked.warnings.push_back(message);
                    }
                }
                auto [prior,fresh]=declarations.emplace(event,std::make_pair(id,mode.text()));
                if (!fresh && prior->second.second!=mode.text())
                    checked.warnings.push_back("event "+event+" conflicts with row "+prior->second.first);
            }
            next.plugins.push_back(std::move(plugin));
            next.report.push_back({{"id",id},{"name",name},{"entry",entry},{"schema",schema},{"inject",inject},{"provides",exports},
                {"optional",schema.value("optional",Names{})},{"isolate",labels},
                {"config",schema.value("config",Json(nullptr))},{"announces",schema.value("announces",false)},
                {"warnings",checked.warnings}});
            next.sources.emplace(id,std::move(source));
        }
    };
    visit(roots,{},Json::array(),Json::object());
    // Keep the raw, pre-expression view for queries. Ordinary single-file
    // projects use document directly.
    if (!next.layers.empty() || !next.ambiguous.empty()) next.composed=std::move(roots);
    for (auto& spec : next.remote) if (!next.routes.contains(spec.route))
        throw std::runtime_error(spec.id+": "+spec.route+" must declare rutis/sessions in inject");
    if (project_state.policy.start_configured && !checking) {
        for (auto& [lang,settings] : runtimes.items()) {
            if ((lang!="py" && lang!="node" && lang!="bun") || nodes.reserved.contains(lang)) continue;
            bool started=false;
            for (auto& [id,rt] : next.processes) if (rt->command.endpoint==lang) started=true;
            if (started) continue;
            std::shared_ptr<Runtime> rt;
            for (auto& [id,old] : project_state.current.processes)
                if (old->command.endpoint==lang && old->rows.empty()) {rt=old;break;}
            if (!rt) {
                auto plan=registry.at(lang)("",settings,base);
                if (plan.candidates.size()!=1) throw std::runtime_error("no local launcher for "+lang);
                rt=std::make_shared<Runtime>();
                rt->command=plan.candidates.front();
                rt->command.host=doc.value("id","host");
                rt->version=++serial;
                rt->policy=settings.value("restart","no");
                rt->session=&connect(*rt);
            }
            next.processes.emplace(rt->version,rt);
            if (rt->session) next.sessions.insert(rt->session);
        }
    }
    for (auto& [endpoint,program] : candidates.binaries) {
        if (!program->binary->eager || project_state.policy.per_row) continue;
        auto& rt=next.processes[program->version];
        if (!rt) rt=program;
        activate(*rt);
        if (rt->session) next.sessions.insert(rt->session);
    }
    // A version with no rows can still serve another activation during
    // the idle interval. Never keep a superseded binary or removed adapter.
    for (auto& [version,old] : project_state.current.processes) {
        if (project_state.policy.per_row || !old->binary || !old->session || old->binary->eager || !old->binary->idle.count() ||
            next.processes.contains(version) || !runtimes.contains(old->binary->language)) continue;
        auto fresh=candidates.binaries.find(old->command.endpoint);
        if (fresh!=candidates.binaries.end() && fresh->second->version!=version) continue;
        auto rt=std::make_shared<Runtime>(*old);
        rt->rows.clear();
        next.processes.emplace(version,rt);
        next.sessions.insert(rt->session);
    }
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
        // An unrelated publication elsewhere in the instance must not
        // restart this row or change its listener registration order.
        auto& plugin=next.plugins.at(i+native.size());
        for (auto& [name,label] : labels)
            if (plugin.inject.contains(name) || plugin.optional.contains(name) || plugin.provides.contains(name))
                d.isolate.try_emplace(name,label);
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
