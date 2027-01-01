#include "loader.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <random>

namespace rutis {
namespace {
std::string new_id() {
    std::random_device generator;
    std::string id;
    for (int i=0;i<8;++i) id += "0123456789abcdef"[generator() & 15];
    return id;
}
void write_rows(const fs::path& file, const Json& previous, const Json& rows, const RuntimeRegistry& registry) {
    if (fs::is_symlink(file)) throw std::runtime_error("cannot edit a symlinked configuration");
    auto doc = Json::parse(std::ifstream(file));
    if (doc!=previous) throw std::runtime_error("configuration changed on disk, reload it first");
    doc["rows"] = rows;
    auto dir = file.parent_path()/(".rutis-edit-"+new_id());
    if (!fs::create_directory(dir)) throw std::runtime_error("cannot stage configuration edit");
    auto temp = dir/"rutis.json";
    struct CleanupFile {
        fs::path file, dir;
        ~CleanupFile() {
            std::error_code ec;
            fs::remove(file,ec);
            fs::remove(dir,ec);
        }
    } cleanup{temp,dir};
    fs::permissions(dir,fs::perms::owner_all);
    std::ofstream out(temp);
    out.exceptions(std::ios::badbit|std::ios::failbit);
    out << doc.dump(2,true) << '\n';
    out.close();
    fs::permissions(temp,fs::status(file).permissions());
    if (read(file,registry)!=previous) throw std::runtime_error("configuration changed during edit");
    fs::rename(temp,file);
}
Json* containing(Json& rows, const std::string& id) {
    for (auto& row : rows) {
        if (row.at("id")==id) return &rows;
        if (row.value("group",false))
            if (auto found=containing(row.at("config"),id)) return found;
    }
    return nullptr;
}
Json& find_row(Json& rows, const std::string& id) {
    auto list=containing(rows,id);
    if (!list) throw std::runtime_error("no such editable row: " + id);
    return *std::find_if(list->begin(),list->end(),[&](auto& r){ return r.at("id")==id; });
}
void insert_row(Json& rows, const Json& args, const Json& row) {
    auto target=&rows;
    if (args.size()>1 && !args.at(1).is_null()) {
        auto& group=find_row(rows,args.at(1).text());
        if (!group.value("group",false)) throw std::runtime_error("parent must be a group");
        target=&group.at("config");
    }
    auto position=args.size()>2 && !args.at(2).is_null() ? args.at(2).get<uint64_t>() : target->size();
    if (position>target->size()) throw std::runtime_error("invalid row position");
    target->push_back(row);
    std::rotate(target->begin()+position,target->end()-1,target->end());
}
Json edit_rows(Json& rows,const std::string& method,const Json& args) {
    if (!args.is_array() || args.empty() || args.size()>3)
        throw std::runtime_error("wrong arguments for "+method);
    if (method=="create") {
        Json row=args.at(0);
        if (!row.is_object() || (!row.contains("name") && !row.value("group",false)))
            throw std::runtime_error("create needs a row with a name");
        if (!row.contains("id")) row["id"]=new_id();
        insert_row(rows,args,row);
        return row.at("id");
    }
    auto id=args.at(0).text();
    auto& target=find_row(rows,id);
    if ((method=="remove" && args.size()==1) || method=="move_to") {
        auto list=containing(rows,id);
        auto item=target;
        list->erase(std::find_if(list->begin(),list->end(),[&](auto& row){return row.at("id")==id;}));
        if (method=="move_to") insert_row(rows,args,item);
    } else {
        if (args.size()!=2) throw std::runtime_error("wrong arguments for " + method);
        auto& value=args.at(1);
        if (method=="update" && !target.value("group",false)) target["config"]=value;
        else if (method=="update" && target.value("group",false) && value.is_object()) {
            if (value.size()!=1 || !value.contains("with") || !value.at("with").is_object())
                throw std::runtime_error("update group with {with: {...}}, edit children separately");
            target["with"]=value.at("with");
        }
        else if (method=="set_disabled") target["disabled"]=value.get<bool>();
        else if (method=="set_isolate") target["isolate"]=value;
        else if (method=="set_inject") target["inject"]=value;
        else if (method=="rename_module" && !target.value("group",false)) target["name"]=value.text();
        else throw std::runtime_error("invalid loader operation: " + method);
    }
    return nullptr;
}
void check_reload(const Json& old, const Json& doc) {
    for (auto key : {"id","format","listen"}) {
        if (old.value(key,Json(nullptr))!=doc.value(key,Json(nullptr)))
            throw std::runtime_error(std::string(key) + " requires restart");
    }
    auto before=old.value("runtimes",Json::object());
    auto after=doc.value("runtimes",Json::object());
    for (auto& [name,settings] : after.items())
        if (!before.contains(name) || before.at(name)!=settings)
            throw std::runtime_error("runtimes." + name + " requires restart");
    if (old.value("observability",Json::object())!=doc.value("observability",Json::object()))
        throw std::runtime_error("observability requires restart");
}
} // namespace

void Host::Impl::instance(std::string group, const std::string& id, std::string parent, bool close, Json with) {
    if (project_state.changing || project_state.current.file.empty()) throw std::runtime_error("configuration is busy");
    if (id.empty() || id.find('/')!=id.npos || id.find('\0')!=id.npos)
        throw std::runtime_error("invalid instance id");
    auto previous=project_state.instances;
    if (close) {
        if (!project_state.instances.erase(id)) throw std::runtime_error("no such instance: " + id);
        // Descendants become unreachable in the next traversal.
    } else {
        if (!parent.empty() && !project_state.instances.contains(parent)) throw std::runtime_error("no such parent instance");
        if (!with.is_object()) throw std::runtime_error("instance with must be an object");
        (void)with.dump();
        if (!project_state.instances.emplace(id,Instance{group,parent,std::move(with)}).second) throw std::runtime_error("duplicate instance");
    }
    try { update(project_state.current.file,{},project_state.current.document,false); }
    catch (...) { project_state.instances=std::move(previous); throw; }
}

Json Host::Impl::manage(const std::string& method, const Json& args) {
    if (method=="status") {
        Json rows=Json::array(), services=Json::array();
        for (auto& [id,d] : core.diagnostics())
            if (id!=builtin) rows.push_back({{"id",id},{"state",state(d.state)}});
        for (auto& [name,id] : core.providers()) if (name.find('\0')==name.npos)
            services.push_back({{"name",name},{"provider",id==builtin ? "host" : id}});
        Json calls=Json::array();
        for (auto& [name,n] : project_state.counts.items()) calls.push_back({{"name",name},{"count",n}});
        Json status={{"rows",rows},{"services",services},{"calls",calls},{"instances",project_state.current.instances}};
        project_state.reload_status(status);
        return status;
    }
    if (project_state.changing || project_state.current.file.empty()) throw std::runtime_error("configuration is busy");
    if (args.empty() || args.size()>(method=="create_instance"?4u:3u)) throw std::runtime_error("wrong arguments for "+method);
    if (method=="create_instance" && args.size()>=2) {
        bool options=args.size()==3 && args.at(2).is_object();
        auto parent=!options && args.size()>2 && !args.at(2).is_null() ? args.at(2).text() : "";
        auto with=options ? args.at(2) : (args.size()>3 ? args.at(3) : Json::object());
        instance(args.at(0).text(),args.at(1).text(),parent,false,std::move(with));
        return args.at(1);
    }
    if (method=="close_instance" && args.size()==1) {
        instance({},args.at(0).text(),{},true);
        return nullptr;
    }
    if (method!="reload" && !project_state.editing) throw std::runtime_error("this host keeps no editable configuration");
    if (method!="reload" && !project_state.current.ambiguous.empty())
        throw std::runtime_error("repair row ids before editing: "+project_state.current.ambiguous);
    auto file=project_state.current.file;
    auto doc=project_state.current.document;
    if (!doc.contains("rows")) doc["rows"]=Json::array();
    auto& rows=doc.at("rows");
    if (method=="reload" && args.size()==1) {
        reload(file,{args.at(0).text()},"module",[&]{return doc;});
        return nullptr;
    }
    Json result;
    if (method=="batch") {
        if (args.size()!=1 || !args.at(0).is_array() || args.at(0).empty())
            throw std::runtime_error("batch expects a non-empty array of edits");
        result=Json::array();
        for (auto& change : args.at(0)) {
            if (!change.is_object() || change.size()!=2 || !change.contains("method") || !change.contains("args"))
                throw std::runtime_error("expected {method,args} for each edit");
            result.push_back(edit_rows(rows,change.at("method").text(),change.at("args")));
        }
    } else result=edit_rows(rows,method,args);
    update(file,{},doc,!project_state.memory);
    return result;
}


void Host::Impl::update(const fs::path& file, const Names& refresh, const Json& doc, bool persist,
                        const Cleanup& accept,std::string* phase) {
    if (phase) *phase="policy";
    if (project_state.changing) throw std::runtime_error("configuration is busy");
    project_state.changing=true;
    struct Reset {
        Impl& host;
        ~Reset() { host.project_state.staging=nullptr; host.project_state.changing=false; }
    } reset{*this};
    auto checkpoint=bus.changes.size();
    try {
        if (!project_state.current.file.empty()) check_reload(project_state.current.document,doc);
        else {
            auto settings=doc.value("observability",Json::object());
            auto mode=settings.value("mode","off");
            recorder.reset();
            if (mode!="off")
                recorder=std::make_shared<Recorder>(mode=="sampled",settings.value("source_map",false));
            core.instrument(recorder);
        }
        if (persist) {
            if (read(file,registry)!=project_state.current.document)
                throw std::runtime_error("configuration changed on disk, reload it first");
            (void)doc.dump();
        }
        if (phase) *phase="prepare";
        auto next = prepare(file,refresh,doc,persist);
        for (auto& [id,item] : project_state.instances)
            if (!project_state.current.instances.contains(id) && !next.instances.contains(id))
                throw std::runtime_error("no active instance group: " + item.group);
        project_state.staging = &next;
        plan_links(next);
        auto previous = refresh.empty() ? std::map<std::string,Diagnostic>{} : core.diagnostics();
        auto commit = [&] {
            if (phase) *phase="commit";
            for (auto& [s,l] : nodes.links)
                if (!s->fault.empty() && next.routes.contains(l.route) && next.routes.at(l.route)==l.config)
                    throw std::runtime_error(s->fault);
            for (auto s : next.sessions)
                if (!s->fault.empty()) throw std::runtime_error(s->fault);
            for (auto& [ctx,why] : wire_state.failures)
                if (ctx.active()) throw std::runtime_error(ctx.id() + ": " + why);
            if (!refresh.empty()) {
                for (auto& [id,d] : core.diagnostics()) {
                    auto old = previous.find(id);
                    if (old!=previous.end() && old->second.state==State::running && d.state==State::waiting)
                        throw std::runtime_error(id + ": reload lost a required service");
                }
            }
            if (accept) {
                for (auto& [id,d] : core.diagnostics())
                    if (d.state!=State::running)
                        throw std::runtime_error(id + ": candidate not running: " + state(d.state));
                accept();
            }
            if (persist) {
                if (read_layers(project_state.layers)!=next.layers)
                    throw std::runtime_error("read-only configuration changed during edit");
                write_rows(file,project_state.current.document,doc.at("rows"),registry);
            }
        };
        if (phase) *phase="apply";
        if (project_state.current.file.empty()) core.load_initial(next.available(),commit);
        else core.reconcile_transactional(next.available(),commit);
        std::erase_if(project_state.instances,[&](auto& item){return !next.instances.contains(item.first);});
        if (project_state.current.events!=next.events) bus.warned.clear();
        if (next.routes!=project_state.current.routes) {
            nodes.accepting.clear();
            for (auto& [id,old] : project_state.current.routes)
                if (!next.routes.contains(id) || next.routes.at(id)!=old) {
                    nodes.dialing.erase(id);
                    nodes.retry.erase(id);
                }
        }
        if (project_state.current.file.empty()) for (auto& [name,port] : next.ports)
            std::cerr << "rutis-host: listening on " << name << " " << port->bound << '\n';
        project_state.current=std::move(next);
        if (!phase) project_state.retire_failures(refresh,persist);
        for (auto it=nodes.links.begin();it!=nodes.links.end();) {
            auto& [s,l]=*it++;
            if (!project_state.current.routes.contains(l.route) || project_state.current.routes.at(l.route)!=l.config) detach(s);
        }
        project_state.staging=nullptr;
    } catch (...) {
        bus.changes.resize(checkpoint);
        project_state.staging=nullptr;
        prune(project_state.current.sessions);
        throw;
    }
    // Queue committed subscriptions and withdrawals before returning.
    // A call immediately following a load can re-enter from a remote node
    // before the application's next poll.
    publish_links();
    publish_rows();
    prune(project_state.current.sessions);
}
} // namespace rutis
