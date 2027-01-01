#include "session.hpp"
#include <algorithm>
#include <cmath>

namespace rutis {
using namespace std::chrono_literals;
namespace {
const Names tags{"instant","datetime","date","time","bytes","uuid","decimal","bigint","map","set"};
bool big_integer(const Json& v) {
    return v.is_number_integer() && std::abs(v.get<double>())>9007199254740991.0;
}
bool extended(const Json& value, unsigned depth=0) {
    if (value.is_live()) throw std::invalid_argument("live view requires an in-process call");
    if (value.is_buffer()) throw std::invalid_argument("shared buffer requires an in-process call");
    if (depth>64) throw std::runtime_error("value nested too deep");
    if (value.is_number_float() && !std::isfinite(value.get<double>())) throw std::invalid_argument("non-finite number");
    if (value.is_binary() || big_integer(value)) return true;
    if (value.is_object()) for (auto& [name,e] : value.items()) if (extended(e,depth+1)) return true;
    if (value.is_array()) for (auto& e : value) if (extended(e,depth+1)) return true;
    return false;
}
// Visit grants in the original frame, including siblings after a rejected
// value. A data node is opaque, even when its fields resemble a reference.
void grants(const Json& wire,const std::function<void(uint64_t)>& fn) {
    if (!wire.is_object() || !wire.contains("type") || !wire.contains("value")) return;
    auto& kind=wire.at("type");
    auto& v=wire.at("value");
    if (kind=="reference" && v.is_object() && v.contains("home") && v.at("home")==false &&
        v.contains("id") && v.at("id").is_number_integer()) {
        auto id=v.at("id").get<uint64_t>();
        if (id) fn(id);
    }
    if ((kind=="list" || kind=="set") && v.is_array()) for (auto& item : v) grants(item,fn);
    if (kind=="map" && v.is_array()) for (auto& item : v) if (item.is_array())
        for (auto& part : item) grants(part,fn);
    if (kind=="record" && v.is_object()) for (auto& [name,item] : v.items()) grants(item,fn);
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
Json References::peer_callback(std::function<Json(Session&,const Json&)> fn) {
    return insert({nullptr,{{"kind","function"},{"origin",Json::array()}},{},{},std::move(fn)});
}
void References::expire(const Json& token) {
    entries_.at(number(token)).fn = {};
}
Json References::decode(Session& session,const Json& wire,unsigned depth) {
    auto first=serial_;
    try {return decode_part(session,wire,depth);}
    catch (...) {
        // Decoding is synchronous. Only this frame allocated these entries.
        entries_.erase(entries_.upper_bound(first),entries_.end());
        try {
            grants(wire,[&](uint64_t id){
                session.channel().send_line(Json{{"op","release"},{"reference",id},{"count",1}}.dump());
            });
        } catch (const std::exception& e) {session.fault=e.what();}
        throw;
    }
}
Json References::decode_part(Session& session,const Json& wire,unsigned depth) {
    if (depth>64) throw std::runtime_error("value nested too deep");
    auto kind=wire.at("type").text();
    if (kind=="undefined") return nullptr;
    auto& value=wire.at("value");
    if (kind=="data") {
        if (extended(value,depth)) throw std::invalid_argument("unsafe integer in data, use bigint");
        return value;
    }
    if (kind=="list" || kind=="record") {
        if (kind=="list" ? !value.is_array() : !value.is_object()) throw std::runtime_error("malformed "+kind);
        auto items=value;
        if (items.is_object()) for (auto& [key,item] : items.items()) item=decode_part(session,item,depth+1);
        else for (auto& item : items) item=decode_part(session,item,depth+1);
        return items;
    }
    if (tags.contains(kind)) {
        if (kind!="map" && kind!="set") return Json::typed(kind,value);
        if (!value.is_array()) throw std::invalid_argument("malformed "+kind);
        Json items=Json::array();
        for (auto& item : value) {
            if (kind=="set") items.push_back(decode_part(session,item,depth+1));
            else {
                if (!item.is_array() || item.size()!=2) throw std::invalid_argument("malformed map entry");
                items.push_back(Json::array({decode_part(session,item.at(0),depth+1),
                                             decode_part(session,item.at(1),depth+1)}));
            }
        }
        return Json::typed(kind,std::move(items));
    }
    if (kind!="reference") throw std::runtime_error("unsupported wire value: " + kind);
    auto id = value.at("id").get<uint64_t>();
    auto type = value.at("kind").get<std::string>();
    if (!id || (type!="function" && type!="object" && type!="future" && type!="plugin"))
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
    if (value.is_live()) throw std::invalid_argument("live view requires an in-process call");
    if (value.is_buffer()) throw std::invalid_argument("shared buffer requires an in-process call");
    if (depth>64) throw std::runtime_error("value nested too deep");
    if (big_integer(value))
        return encode_part(session,Json::typed("bigint",value.dump()),depth,granted);
    if (value.is_binary()) {
        if (value.kind_==Value::Tagged) {
            auto kind=value.type_tag();
            if (!session.supports("value-"+kind))
                throw std::runtime_error(session.endpoint+" does not support "+kind+" (missing value-"+kind+")");
            if (kind!="map" && kind!="set") return *value.data_.tag;
            Json items=Json::array();
            for (auto& item : value.payload()) {
                if (kind=="set") items.push_back(encode_part(session,item,depth+1,granted));
                else items.push_back(Json::array({encode_part(session,item.at(0),depth+1,granted),
                                                   encode_part(session,item.at(1),depth+1,granted)}));
            }
            return {{"type",kind},{"value",std::move(items)}};
        }
        auto id = number(value);
        auto& entry = entries_.at(id);
        auto ref = entry.original;
        if (entry.source==&session) ref["home"]=true;
        else {
            if (ref.at("kind")=="plugin")
                throw std::runtime_error("a plugin definition can only go back to its defining runtime");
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
    if (!extended(value,depth)) return {{"type","data"},{"value",value}};
    auto items=value;
    if (items.is_object()) for (auto& [key,item] : items.items()) item=encode_part(session,item,depth+1,granted);
    else for (auto& item : items) item=encode_part(session,item,depth+1,granted);
    return {{"type",value.is_array() ? "list" : "record"},{"value",std::move(items)}};
}

// Undo only the wire references in a frame that was never published.
// A data node is opaque, including user objects named "type" or "value".
void References::revoke(Session& session, const Json& wire) {
    grants(wire,[&](uint64_t id){release(session,id,1);});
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
std::shared_ptr<Json> References::hold_arguments(const Json& args) {
    // Reentrant calls may contain borrowed callback handles inside
    // containers. Pin those grants until acknowledgement or cancellation.
    Json tokens=Json::object();
    std::function<void(const Json&)> visit=[&](const Json& item) {
        if (item.kind_==Value::Reference) tokens[std::to_string(number(item))]=item;
        else if (item.is_array()) for (auto& v : item) visit(v);
        else if (item.is_object()) for (auto& [key,v] : item.items()) visit(v);
        else if (item.kind_==Value::Tagged) visit(item.payload());
    };
    visit(args);
    return hold(tokens);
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
    if (entry.peer) {
        auto fn=entry.peer;
        return fn(from,decode(from,frame.at("args")));
    }
    Json fields={{"op",op}};
    for (auto key : {"method","property","sync"}) if (frame.contains(key)) fields[key]=frame.at(key);
    return relay(entry,std::move(fields),op=="call" ? decode(from,frame.at("args")) : Json(nullptr));
}
} // namespace rutis
