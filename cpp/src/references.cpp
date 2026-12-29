#include "session.hpp"
#include <algorithm>

namespace rutis {
using namespace std::chrono_literals;
namespace {
const Names tags{"instant","datetime","date","time","bytes","uuid","decimal","bigint"};
bool extended(const Json& value, unsigned depth = 0) {
    if (depth > 65) throw std::runtime_error("value nested too deep");
    if (value.is_binary()) return true;
    if (value.is_object()) for (auto& [name,e] : value.items())
        if (extended(e,depth+1)) return true;
    if (value.is_array()) for (auto& e : value)
        if (extended(e,depth+1)) return true;
    return false;
}
} // namespace

uint64_t References::number(const Json& token) {
    if (token.kind_!=Value::Reference)
        throw std::runtime_error("expected a live reference");
    return token.data_.u;
}
Json References::insert(Entry entry) {
    if (entries_.size() >= 65536) throw std::runtime_error("too many live references");
    entries_.emplace(++serial_,std::move(entry));
    return Json::reference(serial_);
}
Json References::callback(std::function<Json(const Json&)> fn) {
    return insert({nullptr,{{"kind","function"},{"origin",Json::array()}},{},std::move(fn)});
}
void References::expire(const Json& token) {
    entries_.at(number(token)).fn = {};
}
Json References::decode(Session& session, const Json& wire, unsigned depth) {
    if (depth>65) throw std::runtime_error("value nested too deep");
    auto kind = wire.at("type").get<std::string>();
    if (kind=="undefined") return nullptr;
    auto& value = wire.at("value");
    if (kind=="data") return value;
    if (kind=="list" || kind=="record") {
        if (kind=="list" ? !value.is_array() : !value.is_object()) throw std::runtime_error("malformed " + kind);
        auto items = value;
        if (items.is_object()) for (auto& [key,item] : items.items()) item=decode(session,item,depth+1);
        else for (auto& item : items) item=decode(session,item,depth+1);
        return items;
    }
    if (tags.contains(kind) && value.is_string()) return Json::tagged(wire);
    if (kind!="reference") throw std::runtime_error("unsupported wire value: " + kind);
    auto id = value.at("id").get<uint64_t>();
    auto type = value.at("kind").get<std::string>();
    if (!id || (type!="function" && type!="object" && type!="future"))
        throw std::runtime_error("invalid reference");
    if (value.at("home").get<bool>()) {
        auto& entry = entries_.at(id);
        if (!entry.grants.contains(&session) || entry.original.at("kind")!=type)
            throw std::runtime_error("reference not granted");
        return Json::reference(id);
    }
    return insert({&session,value,{},{}});
}
Json References::encode(Session& session, const Json& value, unsigned depth) {
    std::vector<uint64_t> granted;
    try { return encode_part(session,value,depth,granted); }
    catch (...) {
        for (auto id : granted) release(session,id,1);
        throw;
    }
}
Json References::encode_part(Session& session, const Json& value, unsigned depth,
                             std::vector<uint64_t>& granted) {
    if (depth>65) throw std::runtime_error("value nested too deep");
    if (value.is_binary()) {
        if (value.kind_==Value::Tagged) {
            auto wire = *value.data_.tag;
            auto kind = wire.at("type").get<std::string>();
            if (!tags.contains(kind) || !session.caps_.contains("value-"+kind))
                throw std::runtime_error(session.endpoint + " does not support " + kind);
            return wire;
        }
        auto id = number(value);
        auto& entry = entries_.at(id);
        auto ref = entry.original;
        if (entry.source==&session) ref["home"]=true;
        else {
            auto& count = entry.grants[&session];
            granted.push_back(id);
            ++count;
            ref["id"]=id;
            ref["home"]=false;
            if (entry.source) for (auto& origin : ref.at("origin")) {
                auto name=origin.get<std::string>();
                if (name.find('/')==name.npos) origin=entry.source->tag_+name;
            }
        }
        return {{"type","reference"},{"value",ref}};
    }
    if (!extended(value)) return {{"type","data"},{"value",value}};
    auto items=value;
    if (items.is_object()) for (auto& [key,item] : items.items()) item=encode_part(session,item,depth+1,granted);
    else for (auto& item : items) item=encode_part(session,item,depth+1,granted);
    return {{"type",value.is_array() ? "list" : "record"},{"value",std::move(items)}};
}

// Undo only the wire references in a frame that was never published.
// A data node is opaque, including user objects named "type" or "value".
void References::revoke(Session& session, const Json& wire) {
    auto& kind=wire.at("type");
    if (kind=="list") for (auto& item : wire.at("value")) revoke(session,item);
    if (kind=="record") for (auto& [name,item] : wire.at("value").items()) revoke(session,item);
    if (kind=="reference" && !wire.at("value").at("home").get<bool>())
        release(session,wire.at("value").at("id").get<uint64_t>(),1);
}
void References::release(Session& session, uint64_t id, uint64_t count) {
    auto& grants = entries_.at(id).grants;
    auto& held = grants.at(&session);
    if (!count || count>held) throw std::runtime_error("invalid release count");
    if (!(held-=count)) grants.erase(&session);
}
// Only at the outer edge of the pump, after any nested replies have been
// encoded. A forwarded handle keeps its original grant until its last release.
void References::sweep(Session* leaving) {
    for (auto it=entries_.begin(); it!=entries_.end();) {
        auto& entry=it->second;
        if (leaving) {
            entry.grants.erase(leaving);
            if (entry.source==leaving) entry.source=nullptr;
        }
        if (held_.contains(it->first) || !entry.grants.empty()) { ++it; continue; }
        if (auto s=entry.source; s && s->fault.empty()) {
            try {
                s->channel().send_line(Json{{"op","release"},{"reference",entry.original.at("id")},{"count",1}}.dump());
            } catch (const std::exception& e) { s->fault=e.what(); }
        }
        it=entries_.erase(it);
    }
}
Json References::relay(const Entry& entry, Json frame, const Json& args) {
    if (entry.fn) {
        auto fn=entry.fn;
        return fn(args);
    }
    if (!entry.source) throw std::runtime_error("reference expired");
    auto& s=*entry.source;
    s.check_wait(frame.at("op")=="await");
    frame["reference"]=entry.original.at("id");
    if (frame.at("op")=="call") frame["args"]=encode(s,args);
    return s.resolve(s.request(std::move(frame),0ms));
}
Json References::call(const Json& token, const Json& args) {
    auto& entry=entries_.at(number(token));
    if (entry.original.at("kind")!="function") throw std::runtime_error("expected function");
    return relay(entry,{{"op","call"}},args);
}
// An imported service owns its grants until withdrawal, even between turns.
std::shared_ptr<Json> References::hold(const Json& target) {
    std::vector<uint64_t> ids;
    if (target.is_object()) {
        for (auto& [name,ref] : target.items()) ids.push_back(number(ref));
    } else ids.push_back(number(target));
    for (auto id : ids) ++held_[id];
    return std::shared_ptr<Json>(new Json(target),[this,ids](Json* value) {
        delete value;
        for (auto id : ids) if (!--held_.at(id)) held_.erase(id);
    });
}
void References::method_async(const Json& target,const std::string& name,const Json& args,bool sync,AsyncSink sink) {
    auto& entry=entries_.at(number(target.is_object() ? target.at(name) : target));
    if (!entry.source || entry.original.at("kind")!=(target.is_object()?"function":"object"))
        throw std::runtime_error("invalid service reference");
    auto& s=*entry.source;
    s.check_wait();
    Json frame={{"op","call"},{"reference",entry.original.at("id")},{"args",encode(s,args)}};
    if (!target.is_object()) frame["method"]=name;
    if (sync) frame["sync"]=true;
    auto deadline=s.timeout_.count() ? std::chrono::steady_clock::now()+s.timeout_
                                     : std::chrono::steady_clock::time_point::max();
    s.begin(std::move(frame),{std::move(sink),deadline});
}
Json References::method(const Json& target,const std::string& name,const Json& args,bool sync) {
    Json frame={{"op","call"}};
    if (sync) frame["sync"]=true;
    if (!target.is_object()) frame["method"]=name;
    auto& entry=entries_.at(number(target.is_object() ? target.at(name) : target));
    if (entry.original.at("kind")!=(target.is_object() ? "function" : "object"))
        throw std::runtime_error("invalid service reference");
    return relay(entry,frame,args);
}
Json References::forward(Session& from, const Json& frame) {
    auto& entry=entries_.at(frame.at("reference").get<uint64_t>());
    if (!entry.grants.contains(&from)) throw std::runtime_error("reference not granted");
    auto op=frame.at("op").get<std::string>();
    auto expected=op=="await" ? "future" : (op=="get" || frame.contains("method")) ? "object" : "function";
    if (entry.original.at("kind")!=expected) throw std::runtime_error("wrong reference kind");
    Json fields={{"op",op}};
    for (auto key : {"method","property","sync"}) if (frame.contains(key)) fields[key]=frame.at(key);
    return relay(entry,std::move(fields),op=="call" ? decode(from,frame.at("args")) : Json(nullptr));
}
} // namespace rutis
