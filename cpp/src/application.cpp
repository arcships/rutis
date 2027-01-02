#include "loader.hpp"
#include "paths.hpp"
#include <rutis/config.hpp>

namespace rutis {
namespace {
fs::path location(const fs::path& base) {
    return full_path((base.empty()?fs::current_path():base)/"rutis.json");
}
}
void Host::load_document(Json doc,const fs::path& base) {
    auto& project=impl_->project_state;
    if (!project.current.file.empty() && !project.memory)
        throw std::logic_error("cannot switch project storage without shutdown");
    auto file=base.empty() && project.memory ? project.current.file : location(base);
    auto old=project.memory;
    project.memory=true;
    try {
        impl_->reload(file,{},"document",[&]{return validate_document(std::move(doc),impl_->registry);});
    } catch (...) {
        project.memory=old;
        throw;
    }
}
Json Host::with_callback(Callback callback,Callback use) {
    if (!callback || !use) throw std::invalid_argument("expected callback and action");
    auto& refs=impl_->wire_state.refs;
    auto token=refs.hold(refs.callback(std::move(callback)));
    struct End {
        References& refs;
        const Json& token;
        ~End(){refs.expire(token);}
    } end{refs,*token};
    return use(*token);
}
Json Host::document() const {return impl_->project_state.current.document;}
Json Host::composed_rows() const {
    const auto& current=impl_->project_state.current;
    if (!current.composed.is_null()) return current.composed;
    return current.document.value("rows",Json::array());
}
Json Host::row_descriptions() const {
    const auto& project=impl_->project_state.current;
    Json result=Json::object();
    for (const auto& item : project.report) {
        const auto& id=item.at("id").text();
        Json meta=nullptr;
        if (auto src=project.sources.find(id);src!=project.sources.end())
            meta={{"source","runtime"},{"entry",src->second.entry}};
        result[id]={{"schema",item.value("config",Json(nullptr))},{"meta",std::move(meta)},
                    {"warnings",item.value("warnings",Json::array())},{"rejected",nullptr}};
    }
    // A remote schema belongs to a live link and disappears on withdrawal.
    // Never send a schema request from an inspection operation.
    for (const auto& row : project.remote) {
        auto& info=result[row.id];
        info["meta"]={{"source","runtime"},{"session",row.route},{"entry",row.entry}};
        for (const auto& [peer,link] : impl_->nodes.links) {
            if (!peer->fault.empty() || link.route!=row.route) continue;
            auto schema=link.schemas.find(row.entry);
            if (schema!=link.schemas.end()) info["schema"]=schema->second.value("config",Json(nullptr));
        }
    }
    for (const auto& [id,error] : project.rejected)
        if (result.contains(id)) result[id]["rejected"]=error;
    return result;
}
Json Host::check_document(Json document,const fs::path& base) {
    Host probe({impl_->native.begin()+1,impl_->native.end()},impl_->registry);
    auto& state=probe.impl_->project_state;
    state.policy=impl_->project_state.policy;
    state.local_services=impl_->project_state.local_services;
    state.evaluator=impl_->project_state.evaluator;
    probe.impl_->nodes.reserved=impl_->nodes.reserved;
    probe.impl_->nodes.npm_default=impl_->nodes.npm_default;
    probe.impl_->checking=true;
    auto doc=validate_document(std::move(document),impl_->registry);
    return probe.impl_->prepare(location(base),{},doc,true,true).report;
}
void Host::reconcile_rows(Json rows,bool persist) {
    auto& state=impl_->project_state;
    if (state.current.file.empty()) throw std::logic_error("load a project first");
    if (persist && (state.memory || !state.editing)) throw std::logic_error("no editable configuration file");
    auto doc=state.current.document;
    doc["rows"]=std::move(rows);
    auto layers=std::exchange(state.memory_layers,Json::array());
    try { impl_->update(state.current.file,{},validate_document(std::move(doc),impl_->registry),persist); }
    catch (...) { state.memory_layers=std::move(layers); throw; }
}
void Host::reconcile_layers(Json layers,std::string editable) {
    auto& state=impl_->project_state;
    if (!state.memory || state.current.file.empty()) throw std::logic_error("load an in-memory project first");
    if (!layers.is_array()) throw std::invalid_argument("expected layers");
    auto doc=state.current.document;
    doc["rows"]=Json::array();
    if (!editable.empty()) {
        if (layers.empty() || layers.at(layers.size()-1).at("name")!=editable)
            throw std::invalid_argument("editable layer must be last");
        const auto& last=layers.at(layers.size()-1);
        auto& patches=last.at("patches");
        if (patches.size()>1 || (!patches.empty() && (patches.at(0).size()!=1 || !patches.at(0).contains("insert"))))
            throw std::invalid_argument("editable layer must contain one row insertion");
        if (!patches.empty()) doc["rows"]=patches.at(0).at("insert");
        layers.erase(layers.end()-1);
    }
    auto old=std::exchange(state.memory_layers,std::move(layers));
    try { impl_->update(state.current.file,{},validate_document(std::move(doc),impl_->registry),false); }
    catch (...) { state.memory_layers=std::move(old); throw; }
}
void Host::register_service(const std::string& name,Service service) {
    if (!impl_->root || !impl_->root->active()) throw std::logic_error("host is not running");
    if (name.starts_with("rutis/")) throw std::invalid_argument("reserved service");
    impl_->root->provide(name,std::move(service));
    impl_->registered.insert(name);
    impl_->settle();
}
void Host::unregister_service(const std::string& name) {
    if (!impl_->root || !impl_->registered.erase(name)) throw std::invalid_argument("unknown host service: "+name);
    impl_->root->withdraw(name);
    impl_->settle();
}
void Host::local_runtime(std::string name,bool npm_default) {
    if (!impl_->project_state.current.file.empty() || name.empty() ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=name.npos)
        throw std::invalid_argument("declare the local runtime before loading");
    if (npm_default) {
        if (!impl_->nodes.npm_default.empty() && name!=impl_->nodes.npm_default)
            throw std::invalid_argument("only one default runtime for unprefixed modules");
        impl_->nodes.npm_default=name;
    }
    impl_->nodes.reserved.insert(std::move(name));
}
} // namespace rutis
