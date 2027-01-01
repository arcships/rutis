#include "views.hpp"
#include <algorithm>
#include <chrono>

namespace rutis::embedded {
namespace {
std::atomic_uint64_t serial=0;
struct Links {
    std::mutex mutex;
    std::map<Engine*,std::map<Engine*,size_t>> outgoing;
    bool reaches(Engine* from,Engine* target,std::set<Engine*>& seen) {
        if (from==target) return true;
        auto i=outgoing.find(from);
        if (i==outgoing.end() || !seen.insert(from).second) return false;
        for (auto& [next,_]:i->second) if (reaches(next,target,seen)) return true;
        return false;
    }
};
Links& links() {
    // The platform may have detached interpreter threads at process exit.
    static auto* state=new Links;
    return *state;
}
void checkWrite(const Value& v,Engine* owner) {
    if (v.is_live()) {
        auto* src=nodeOf(v)->owner;
        if (src!=owner && (!src || !owner ||
            !(src->pythonHeap() || src->jsHeap()) || !(owner->pythonHeap() || owner->jsHeap())))
            throw std::runtime_error("foreign graph edge");
    } else if (v.is_array()) {
        for (const auto& item:v) checkWrite(item,owner);
    } else if (v.is_object()) {
        for (const auto& [_,item]:v.items()) checkWrite(item,owner);
    } else if (v.is_buffer()) throw std::runtime_error("cannot graft a borrowed buffer");
}
}
PortValue::PortValue(Kind k):kind(k),id(++serial) {}
NodePtr nodeOf(const Value& v) {
    auto ptr=std::dynamic_pointer_cast<PortValue>(detail::LiveAccess::get(v));
    if (!ptr) throw std::runtime_error("unknown view");
    return ptr;
}
Proxy::Proxy(const Value& v,Engine* consumer):value(v),from(consumer),to(nodeOf(v)->owner),native(nodeOf(v).get()) {
    if (!to) return;
    if (auto origin=to->origin.lock()) origin->watch(from->consumer);
    auto& graph=links();
    std::lock_guard lock(graph.mutex);
    auto route=graph.outgoing.find(from);
    if (route!=graph.outgoing.end()) {
        auto edge=route->second.find(to);
        if (edge!=route->second.end()) {
            ++edge->second;
            return;
        }
    }
    // Only track engine pairs. Multiple proxies increment the same edge.
    // Never create a cross-heap cycle that stock collectors cannot see.
    std::set<Engine*> seen;
    if (graph.reaches(to,from,seen))
        throw std::runtime_error("cross-heap cycle rejected. Pass a value or release the previous view");
    auto& edges=graph.outgoing[from];
    try {edges.emplace(to,1);}
    catch (...) {
        if (edges.empty()) graph.outgoing.erase(from);
        throw;
    }
}
Proxy::~Proxy() {
    if (!to) return;
    auto& graph=links();
    std::lock_guard lock(graph.mutex);
    auto& edges=graph.outgoing.at(from);
    if (!--edges.at(to)) edges.erase(to);
    if (edges.empty()) graph.outgoing.erase(from);
    // The value releases its pin after the lock is dropped.
}

static Value apply(const Value& v,const std::string& op,const Value& key,const Value& val) {
    auto n=nodeOf(v);
    if (n->kind==PortValue::JsText && op=="len") return n->length;
    if (n->string() || (n->kind==PortValue::JsText && op!="slice"))
        throw std::runtime_error("expected container view");
    if (!n->owner) return n->operation(op,key,val);
    if (op=="set" || op=="insert" || op=="push" || op=="unshift") checkWrite(val,n->owner);
    return n->owner->access([n,op,key,val] {
        if (op=="set" || op=="insert" || op=="del" || op=="pop" || op=="shift" ||
            op=="push" || op=="unshift" || op=="add") {
            n->revoke();
            ++n->version;
        }
        return n->operation(op,key,val);
    });
}
Value access(const Value& v,const std::string& op,const Value& key,const Value& val) {
    return apply(v,op,key,val);
}
const Value* Proxy::cached(uint64_t index) {
    if (!native || !page.is_array() || index<base || index-base>=page.size() ||
        !from->adaptiveReply || invocation!=from->invocation ||
        epoch!=to->waiting.load() || version!=native->version.load()) return nullptr;
    run=index==next ? run+1 : 1;
    next=index+1;
    return &page.at(index-base);
}
Value Proxy::invoke(const std::string& op,const Value& key,const Value& val) {
    handle();
    if (op=="get" || op=="len" || op=="has") if (auto* w=window()) {
        if (op=="len") return native->kind==PortValue::Array ? w->integers.size() : w->fields.size();
        if (native->kind==PortValue::Array && key.is_number_integer()) {
            auto i=key.get<uint64_t>();
            if (op=="has") return i<w->integers.size();
            if (i<w->integers.size()) return w->integers[i];
        } else if (key.is_string() && w->fields.is_object()) {
            if (op=="has") return w->fields.contains(key.text());
            if (w->fields.contains(key.text())) return w->fields.at(key.text());
        }
    }
    if (op=="get" && to && from->adaptiveReply && key.is_number_integer()) {
        auto ticket=to->waiting.load();
        auto* n=native;
        if ((ticket&1) && n->kind==PortValue::Array) {
            auto index=key.get<uint64_t>(),revision=n->version.load();
            if (epoch!=ticket || invocation!=from->invocation || version!=revision) {
                page=nullptr;
                epoch=ticket;
                invocation=from->invocation;
                version=revision;
                run=0;
            }
            run=index==next ? run+1 : 1;
            next=index+1;
            // A sequential run justifies one bounded transfer. No speculative
            // getters, objects or text. A write or a resumed owner invalidates it.
            if (run>=3) {
                base=index;
                page=apply(value,"page",index,{});
                if (page.is_array() && !page.empty()) {
                    return page.at(0);
                }
                run=0;
            }
        }
    }
    return apply(value,op,key,val);
}

namespace {
struct Tree : std::enable_shared_from_this<Tree> {
    Value root;
    std::mutex mutex;
    std::unordered_map<const Value*,std::weak_ptr<PortValue>> cache;
    explicit Tree(Value src):root(std::move(src)) {}
    Value at(const Value& v) {
        if (!v.is_array() && !v.is_object() && !v.is_string()) return v;
        std::lock_guard guard(mutex);
        auto& entry=cache[&v];
        if (auto found=entry.lock()) return detail::LiveAccess::wrap(found);
        if (v.is_string() && std::any_of(v.text().begin(),v.text().end(),
            [](unsigned char c){return c>=128;})) return v;
        auto n=std::make_shared<PortValue>(v.is_string() ? PortValue::Latin1 :
                                         v.is_array() ? PortValue::Array : PortValue::Record);
        n->lifetime=shared_from_this();
        if (v.is_string()) {
            n->chars=const_cast<char*>(v.text().data());
            n->length=v.text().size();
        } else n->operation=[this,&v](const std::string& op,const Value& k,const Value&) -> Value {
            if (op=="len") return v.size();
            if (op=="keys") {
                auto keys=Value::array();
                for (auto& [key,_]:v.items()) keys.push_back(key);
                return keys;
            }
            if (op=="has") return v.is_array() ? k.get<uint64_t>()<v.size() : v.contains(k.text());
            if (op!="get") throw std::runtime_error("read-only C++ view");
            if (v.is_array() ? k.get<uint64_t>()>=v.size() : !v.contains(k.text()))
                throw std::runtime_error("missing graph key");
            return at(v.is_array() ? v.at(k.get<uint64_t>()) : v.at(k.text()));
        };
        entry=n;
        return detail::LiveAccess::wrap(n);
    }
};
void validate(const Value& v,unsigned depth) {
    if (depth>128 || v.is_live() || v.is_binary()) throw std::invalid_argument("expected data tree");
    if (v.is_object()) for (auto& [_,item]:v.items()) validate(item,depth+1);
    if (v.is_array()) for (auto& item:v) validate(item,depth+1);
}
}
}
namespace rutis {
Value view(Value source) {
    embedded::validate(source,0);
    auto tree=std::make_shared<embedded::Tree>(std::move(source));
    return tree->at(tree->root);
}
Value view_get(const Value& v,const Value& k) { return embedded::access(v,"get",k); }
void view_set(const Value& v,const Value& k,const Value& x) { embedded::access(v,"set",k,x); }
int64_t view_add(const Value& v,const Value& key,int64_t delta) {
    return embedded::access(v,"add",key,delta).get<int64_t>();
}
size_t view_size(const Value& v) {
    auto node=embedded::nodeOf(v);
    return node->string()?node->length:embedded::access(v,"len").get<uint64_t>();
}
std::string view_text(const Value& v) {
    auto n=embedded::nodeOf(v);
    if (n->kind==embedded::PortValue::JsText) return embedded::access(v,"slice",0,n->length).text();
    if (!n->string()) throw std::runtime_error("expected text view");
    std::string out;
    for (size_t i=0;i<n->length;++i) {
        uint32_t c=n->kind==embedded::PortValue::Latin1 ?
            static_cast<uint8_t*>(n->chars)[i] : static_cast<uint16_t*>(n->chars)[i];
        if (c>=0xd800 && c<=0xdfff) throw std::runtime_error("invalid Unicode scalar");
        if (c<128) {out+=static_cast<char>(c);continue;}
        if (c<2048) out+=static_cast<char>(192|(c>>6));
        else {out+=static_cast<char>(224|(c>>12));out+=static_cast<char>(128|((c>>6)&63));}
        out+=static_cast<char>(128|(c&63));
    }
    return out;
}
}
