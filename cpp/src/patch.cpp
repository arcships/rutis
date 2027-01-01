#include <rutis/config.hpp>
#include <deque>
#include <stdexcept>

namespace rutis {
namespace {
bool truthy(const Json& v) {
    if (v.is_null()) return false;
    if (v.is_bool()) return v.get<bool>();
    if (v.is_string()) return !v.text().empty();
    if (v.is_number()) return v.get<double>()!=0;
    return true;
}
bool group(const Json& v) {
    return v.is_object() && v.contains("group") && truthy(v.at("group"));
}
std::string row_id(const Json& v) {
    if (v.is_object() && v.contains("id") && v.at("id").is_string()) return v.at("id").text();
    return {};
}
// Indices outlive config replacement. A later patch can address a detached
// child, but a raw replacement array must never gain its own index.
struct Node {
    Json row, overrides=Json::object();
    size_t owner=0;
    bool replaced=false, nested=false;
    std::vector<size_t> children;
};
struct Composer {
    std::deque<Node> arena;
    std::map<std::string,size_t> ids;
    std::vector<size_t> roots;
    Json origins=Json::array(), warnings=Json::array();
    size_t build(const Json& value,size_t owner,bool raw) {
        auto key=arena.size();
        arena.emplace_back();
        auto& node=arena.back();
        node.owner=owner;
        node.replaced=raw;
        if (group(value) && value.contains("config") && value.at("config").is_array()) {
            node.nested=true;
            node.row=Json::object();
            for (auto& [k,v] : value.items()) if (k!="config") node.row[k]=v;
            for (auto& child : value.at("config"))
                node.children.push_back(build(child,owner,raw));
        } else node.row=value;
        auto id=row_id(value);
        if (!raw && !id.empty()) ids[id]=key;
        return key;
    }
    void apply(const Json& patch,const std::string& name,size_t layer,size_t index) {
        auto warn=[&](const std::string& message) {
            warnings.push_back({{"layer",name},{"index",index},{"message",message}});
        };
        if (!patch.is_object()) throw std::runtime_error(name+": expected patch object");
        for (auto k : {"id","name"}) if (patch.contains(k) && !patch.at(k).is_null() && !patch.at(k).is_string())
            throw std::runtime_error(name+": expected string "+k);
        auto id=row_id(patch);
        bool insert=patch.contains("insert") && !patch.at("insert").is_null();
        if (insert && !patch.at("insert").is_array()) throw std::runtime_error(name+": expected insert array");
        if (id.empty()) {
            if (!insert) return warn("patch: id is required for non-insert patches");
            for (auto& v : patch.at("insert")) roots.push_back(build(v,layer,false));
            return;
        }
        auto quoted=Json(id).dump();
        auto target=ids.find(id);
        if (target==ids.end())
            return warn(std::string(insert?"patch insert":"patch")+": entry "+quoted+" not found");
        auto& row=arena.at(target->second);
        if (insert) {
            if (!group(row.row)) return warn("patch insert: entry "+quoted+" is not a group");
            if (!row.nested) {
                if (row.row.contains("config") && row.row.at("config").is_array()) {
                    auto owner=row.overrides.contains("config") ? row.overrides.at("config").get<uint64_t>() : 0;
                    for (auto& v : row.row.at("config")) row.children.push_back(build(v,owner,true));
                }
                row.row.erase("config");
                row.nested=true;
            }
            for (auto& v : patch.at("insert")) row.children.push_back(build(v,layer,false));
            return;
        }
        auto expected=patch.value("name",Json(nullptr));
        auto actual=row.row.value("name",Json(nullptr));
        if (expected.is_string() && !expected.text().empty() && expected!=actual)
            return warn("patch: name mismatch for "+quoted+" (expected "+actual.dump()+", got "+expected.dump()+"), skipping");
        for (auto& [key,value] : patch.items()) {
            if (key=="id" || key=="insert" || key=="name") continue;
            if (key=="config") {row.children.clear();row.nested=false;}
            row.row[key]=value;
            row.overrides[key]=layer;
        }
    }
    Json materialize(size_t key,const Json& parent,unsigned depth) {
        if (depth>=128) throw std::runtime_error("patch group nesting exceeds 128");
        auto& node=arena.at(key);
        if (!node.row.is_object()) return node.row;
        auto name=row_id(node.row);
        auto id=name.empty()?Json(nullptr):Json(name);
        origins.push_back({{"id",id},{"parent",parent},{"layer",node.owner},
                           {"replaced",node.replaced},{"overridden",node.overrides}});
        if (!node.nested && group(node.row) && node.row.contains("config") && node.row.at("config").is_array()) {
            auto owner=node.overrides.contains("config") ? node.overrides.at("config").get<uint64_t>() : 0;
            for (auto& v : node.row.at("config")) node.children.push_back(build(v,owner,true));
            node.nested=true;
        }
        auto row=std::move(node.row);
        if (node.nested) {
            Json children=Json::array();
            for (auto child : node.children) children.push_back(materialize(child,id,depth+1));
            row["config"]=std::move(children);
        }
        return row;
    }
};
} // namespace
Json compose_patches(const Json& layers) {
    if (!layers.is_array()) throw std::runtime_error("expected patch layers");
    Composer c;
    size_t layer=0;
    for (auto& item : layers) {
        auto name=item.is_object() && item.contains("name") ? item.at("name").text() : std::to_string(layer);
        auto& patches=item.is_object() ? item.at("patches") : item;
        if (!patches.is_array()) throw std::runtime_error(name+": expected patch array");
        size_t index=0;
        for (auto& patch : patches) c.apply(patch,name,layer,index++);
        ++layer;
    }
    Json rows=Json::array();
    for (auto key : c.roots) rows.push_back(c.materialize(key,nullptr,0));
    return {{"rows",std::move(rows)},{"origins",std::move(c.origins)},{"warnings",std::move(c.warnings)}};
}
} // namespace rutis
