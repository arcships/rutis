// Included inside module.cpp's private namespace. IDs survive replacement.
// References are a distinct field kind, never inferred from user strings.
unsigned module_kind(const Json& v) {
    if (v.is_null()) return 1;
    if (v.is_bool()) return 2;
    if (v.is_number_integer()) return 3;
    if (v.is_number_float()) return 4;
    if (v.is_string()) return 5;
    if (v.is_array()) return 6;
    if (v.is_object()) return 7;
    return 0;
}
struct GraphSchema {
    struct Field {
        unsigned kind=0;
        std::string target,previous;
        Json initial;
        bool has_default=false;
    };
    using Fields=std::map<std::string,Field>;
    std::map<std::string,Fields> types;

    void declare(const char* type,const char* name,const char* kind,const char* initial) {
        if (!type || !*type || !name || !*name || !kind)
            throw std::runtime_error("invalid graph declaration");
        std::string k=kind;
        Field f;
        if (k=="integer") f.kind=3;
        else if (k=="real") f.kind=4;
        else if (k=="boolean") f.kind=2;
        else if (k=="string") f.kind=5;
        else if (k.starts_with("ref:") && k.size()>4) f.target=k.substr(4);
        else throw std::runtime_error("unknown graph field kind: "+k);
        if (initial) {
            f.has_default=true;
            f.initial=f.kind==5 ? Json(initial) : Json::parse(initial);
            if (f.kind ? !rutis_checked::accepts(f.kind,module_kind(f.initial)) : !f.initial.is_null())
                throw std::runtime_error("invalid graph field default: "+std::string(name));
        }
        if (!types[type].emplace(name,std::move(f)).second)
            throw std::runtime_error("duplicate graph field: "+std::string(name));
    }
    void rename(const char* type,const char* name,const char* previous) {
        if (!type || !name || !previous || !*previous || std::string(name)==previous)
            throw std::runtime_error("invalid graph rename");
        auto& f=types.at(type).at(name);
        if (!f.previous.empty()) throw std::runtime_error("duplicate graph rename");
        f.previous=previous;
    }
    void check() const {
        for (auto& [type,fields]:types) {
            Names aliases;
            for (auto& [name,f]:fields) {
                if (!f.target.empty() && !types.contains(f.target))
                    throw std::runtime_error("unknown graph target: "+f.target);
                if (!f.previous.empty()) {
                    if (!rutis_checked::unique(aliases.contains(f.previous),fields.contains(f.previous)))
                        throw std::runtime_error("ambiguous graph rename: "+f.previous);
                    aliases.insert(f.previous);
                }
            }
        }
    }

    // Validate every edge against the complete old ID table. Build a private
    // candidate so a failure cannot publish any partially migrated nodes.
    Json migrate(const Json& graph,bool upgrade) const {
        if (!graph.is_object() || graph.size()!=3 || !graph.contains("$rutis_graph") ||
            graph.at("$rutis_graph")!=1 || !graph.at("nodes").is_object())
            throw std::runtime_error("invalid graph snapshot");
        const auto& nodes=graph.at("nodes");
        const auto& root=graph.at("root").text();
        if (root.empty() || !nodes.contains(root)) throw std::runtime_error("missing graph root");
        Json next=Json::object();
        for (auto& [id,node]:nodes.items()) {
            if (id.empty() || !node.is_object() || node.size()!=2 || !node.at("fields").is_object())
                throw std::runtime_error("invalid graph node: "+id);
            auto& type=node.at("type").text();
            if (!types.contains(type)) throw std::runtime_error("unknown graph class: "+type);
            auto& old=node.at("fields");
            Json fields=Json::object();
            size_t consumed=0;
            for (auto& [name,f]:types.at(type)) {
                bool present=old.contains(name);
                bool alias=upgrade && !f.previous.empty() && old.contains(f.previous);
                const Json* v=&f.initial;
                if (rutis_checked::pick(present,alias)) {
                    v=&old.at(present ? name : f.previous);
                    ++consumed;
                } else if (present || alias || !f.has_default)
                    throw std::runtime_error("missing or ambiguous graph field: "+id+"."+name);
                if (f.kind) {
                    if (!rutis_checked::accepts(f.kind,module_kind(*v)))
                        throw std::runtime_error("graph field type mismatch: "+id+"."+name);
                } else if (!v->is_null()) {
                    if (!v->is_object() || v->size()!=1 || !v->contains("$ref"))
                        throw std::runtime_error("expected graph reference: "+id+"."+name);
                    auto& target=v->at("$ref").text();
                    bool exists=nodes.contains(target);
                    if (!rutis_checked::linked(exists,exists && nodes.at(target).at("type")==f.target))
                        throw std::runtime_error("dangling or mistyped graph reference: "+id+"."+name);
                }
                fields[name]=*v;
            }
            if (consumed!=old.size()) throw std::runtime_error("unmapped graph field: "+id);
            next[id]=Json{{"type",type},{"fields",std::move(fields)}};
        }
        // Only keys of nodes are inserted, once each, after validating every edge.
        if (!transition::publish_graph(next.is_object(),next.size()==nodes.size()))
            throw std::runtime_error("incomplete graph migration");
        return Json{{"$rutis_graph",1},{"root",root},{"nodes",std::move(next)}};
    }
};
