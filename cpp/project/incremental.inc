// The initial live pass binds the standalone app graph to the linked host.
// A short IR fingerprint is an invalidation key, never an ABI substitute.
struct Bound {
    usize slot=0;
    volatile u64* cell=nullptr;
    u64 shape=0, address=0;
    Vec<Pair<u64,u64>> calls, data;
};
using Bindings=UnorderedMap<String,Vec<Bound>>;
inline Bindings catalog_rows;
inline Vec<u64> native_exceptions;
String origin(u64 file,u64 line,u64 type) {
    return std::to_string(file)+"/"+std::to_string(line)+"/"+std::to_string(type);
}
void load_catalog(volatile u64* words) {
    if (!words || words[0]!=magic || words[2]>max_words || words[2]<=header ||
        words[1]>(words[2]-header-1)/8) throw std::runtime_error("missing FTLC project catalog");
    const usize capacity=words[2];
    usize n=header+words[1];
    auto take=[&]() -> u64 {
        if (n>=capacity) throw std::runtime_error("invalid FTLC project catalog");
        return words[n++];
    };
    for (usize count=take();count;--count) native_exceptions.push_back(take());
    for (usize i=0;i<words[1];++i) {
        Bound item;
        item.slot=i;
        item.cell=words+header+i;
        auto file=take(), line=take(), type=take();
        item.shape=take(); item.address=take();
        for (auto* list:{&item.calls,&item.data}) {
            usize count=take();
            for (usize j=0;j<count;++j) {
                auto key=take(),addr=take();
                list->push_back({key,addr});
            }
        }
        catalog_rows[origin(file,line,type)].push_back(std::move(item));
    }
    if (n!=capacity) throw std::runtime_error("trailing FTLC project catalog data");
}


struct Node {
    String name, file;
    u32 line=0;
    u64 abi=0;
    Hash128 fingerprint{};
    const Bound* native=nullptr;
    Vec<String> callees;
    String initial_targets;
    bool original_calls=false;
};
using Graph=UnorderedMap<String,Node>;
inline Graph live, candidate;
inline UnorderedMap<String,UnorderedSet<String>> incoming;
inline String edit_id;
inline UnorderedMap<Function*,String> ids;
inline UnorderedMap<String,int> occurrence;
inline usize visits=0, generated=0, bound=0, edges=0, published=0, callers=0;
inline Vec<String> changed;
inline String description;
inline bool initial=true;
// An editor save may veto the batch after linking, before publication.
// This hook runs only on the compiler thread while the owner is parked.
inline void (*save_source)()=nullptr;

#include "link.inc"

void begin() {
    project_fragment=false; edit_id.clear();
    visits=generated=published=callers=0;
    ids.clear(); occurrence.clear(); candidate.clear(); changed.clear();
    ProjectFiles::spans.clear();
    description.clear();
}
String identity(Function& f,const Location& pos) {
    return pos.file+"|"+std::to_string(signature(f))+"|"+std::to_string(ProjectFiles::ordinal(pos.file,pos.line));
}
bool reuse(Function& f,Module& m,const CodegenOptions& opts) {
    ++visits;
    auto pos=locate(&f);
    if (pos.file.empty() || f.is_runtime) return true;
    String id=edit_id;
    if (!project_fragment) {
        auto prefix=identity(f,pos);
        id=prefix+"|"+std::to_string(occurrence[prefix]++);
    } else if (id.empty() || !candidate.empty() || live.at(id).abi!=signature(f)) {
        throw std::runtime_error("changed-abi");
    }
    ids[&f]=id;
    auto& node=candidate[id];
    node.name=f.name; node.file=pos.file; node.line=pos.line; node.abi=signature(f);
    CodeRefs refs;
    node.fingerprint=code_key(f,m,opts,"rutis-project-1",refs,true,true);
    // FTLC's portable cache encodes callee ordinals. Distinguish two
    // different overloads that happen to share the same lowered call shape.
    for (auto* target:refs.callees.list) {
        auto p=locate(target);
        auto key=p.file.empty()?std::to_string(signature(*target)):identity(*target,p);
        node.fingerprint.hi=fnv1a(key,node.fingerprint.hi);
    }
    auto old=live.find(id);
    if (old!=live.end()) {
        node.native=old->second.native;
        node.initial_targets=old->second.initial_targets;
        if (node.fingerprint==old->second.fingerprint) {
            node.callees=old->second.callees;
            return true;
        }
    }
    changed.push_back(id);
    ++generated;
    return false;
}
void bind(Node& node,const FuncCode& c,const Module& m) {
    auto it=catalog_rows.find(origin(fnv1a(node.file),node.line,node.abi));
    if (it==catalog_rows.end()) return;
    auto shape=code_shape(c);
    for (auto& b:it->second) {
        if (b.shape!=shape || b.calls.size()!=c.calls.size() || b.data.size()!=c.abs.size()) continue;
        bool match=true;
        for (usize i=0;i<c.calls.size();++i)
            if (b.calls[i].first!=signature(*c.calls[i].target)) match=false;
        for (usize i=0;i<c.abs.size();++i) {
            auto& r=c.abs[i];
            if (!r.is_string && !r.code && !r.local && !r.pool)
                if (b.data[i].first!=data_key(m.globals.at(r.index),r.tls)) match=false;
        }
        if (!match) continue;
        if (node.native) {node.native=nullptr;return;}
        node.native=&b;
    }
    if (!node.native) return;
    const auto& b=*node.native;
    for (usize i=0;i<c.calls.size();++i)
        if (!c.calls[i].table && !ids.contains(c.calls[i].target))
            remember(runtime_targets,b.calls[i].first,b.calls[i].second);
    for (usize i=0;i<c.abs.size();++i) {
        auto& r=c.abs[i];
        if (b.data[i].first) remember(global_targets,(u64(r.index)+1)*2+r.tls,b.data[i].second);
    }
}
// Optional integration check. Link each unedited bound body into its own
// temporary RX image and check the resolved calls/data against the host.
void verify_links(Module& m) {
    usize passed=0, failed=0;
    for (auto* f:m.funcs) {
        if (!ids.contains(f) || !f->code) continue;
        auto& node=candidate.at(ids.at(f));
        if (!node.native) continue;
        const auto& c=*static_cast<FuncCode*>(f->code);
        try {
            Page page;
            PinBatch batch;
            node.original_calls=true;
            link_body(m,*f,c,node,page,batch);
            ++passed;
        } catch (const std::exception& e) {
            ++failed;
            std::fprintf(stderr,"project check failed %s %s\n",node.name.c_str(),e.what());
        }
    }
    std::fprintf(stderr,"project check linked=%zu failed=%zu\n",passed,failed);
    if (failed) throw std::runtime_error("initial relocation mismatch");
}
void capture(Module& m) {
    struct Free {
        Module& m;
        ~Free(){for (auto* f:m.funcs) {delete static_cast<FuncCode*>(f->code); f->code=nullptr;}}
    } cleanup{m};
    if (!project_fragment) {
        ProjectFiles::check(initial);
        for (usize i=0;i<project_exceptions.size();++i)
            if (i>=native_exceptions.size() || native_exceptions[i]!=fnv1a(project_exceptions[i]))
                throw std::runtime_error("rebuild-required exception types");
        static Hash128 static_data;
        KeyWords keys;
        // String-pool indices can move on an unrelated edit. Compare their
        // actual bytes and the referenced globals, not their transient offsets.
        CodeRefs refs;
        for (usize i=0;i<m.globals.size();++i) refs.globals.ordinal(i32(i));
        for (usize i=0;i<m.globals.size();++i) {
            keys.field(m.globals[i].name);
            key_global(keys,m,i,true,&refs);
        }
        auto data=Hasher().add(StringView(reinterpret_cast<const char*>(keys.w.data()),keys.w.size()*8)).finish();
        if (initial) static_data=data;
        else if (!(data==static_data)) throw std::runtime_error("rebuild-required static data");
        if (!initial && live.size()!=candidate.size()) throw std::runtime_error("rebuild-required function set");
    } else if (candidate.size()!=1 || !candidate.contains(edit_id)) {
        throw std::runtime_error("fragment-identity");
    }
    struct Update {
        const Bound* binding;
        u64 address;
        Unique<Page> page;
    };
    Vec<Update> writes;
    PinBatch batch;
    usize bytes=retained;
    UnorderedSet<usize> slots;
    for (auto* f:m.funcs) {
        auto found=ids.find(f);
        if (found==ids.end() || !f->code) continue;
        auto& node=candidate.at(found->second);
        auto& c=*static_cast<FuncCode*>(f->code);
        String targets;
        for (auto& call:c.calls) {
            auto it=ids.find(call.target);
            if (it!=ids.end()) node.callees.push_back(it->second);
            targets+=call.table ? "T" : "C";
            targets+=it==ids.end()?std::to_string(signature(*call.target)):it->second;
            targets+='\n';
        }
        if (initial) {
            node.initial_targets=std::move(targets);
            bind(node,c,m);
            continue;
        }
        if (!node.native) throw std::runtime_error("rebuild-required unbound "+node.name);
        // Only the owner thread executes project code. main and run are
        // the frames surrounding the safe point. The asynchronous signal
        // callbacks must also stay in the original image.
        if (node.file=="cpp/src/main.cpp" && (node.name.starts_with("main") ||
            node.name.ends_with("::run") || node.name.ends_with("::stop") ||
            node.name.contains("__lambda") || node.name.contains("__thunk")))
            throw std::runtime_error("rebuild-required active root "+node.name);
        if (!slots.insert(node.native->slot).second)
            throw std::runtime_error("rebuild-required ambiguous entry");
        node.original_calls=node.initial_targets==targets;
        auto page=std::make_unique<Page>();
        auto address=link_body(m,*f,c,node,*page,batch);
        auto& old=images.at(node.native->slot);
        if (old) bytes-=old->used;
        bytes+=page->used;
        writes.push_back({node.native,address,std::move(page)});
        if (!description.empty()) description+=",";
        description+=node.name;
    }
    if (initial && std::getenv("RUTIS_FTLC_VERIFY")) verify_links(m);
    if (initial) {
        usize count=0;
        for (auto& [key,rows]:catalog_rows) count+=rows.size();
        images.resize(count);
    }
    if (bytes+batch.bytes>image_limit) throw std::runtime_error("rebuild-required JIT memory limit");
    if (project_fragment) {
        auto& old=live.at(edit_id);
        auto& next=candidate.at(edit_id);
        if (save_source) save_source();
        if (old.callees!=next.callees) {
            for (auto& dep:old.callees) incoming[dep].erase(edit_id);
            for (auto& dep:next.callees) incoming[dep].insert(edit_id);
        }
        if (!writes.empty()) callers=incoming[edit_id].size();
        edges=edges-old.callees.size()+next.callees.size();
        old=std::move(next);
    } else {
        decltype(incoming) reverse;
        usize linked=0, sites=0;
        for (auto& [id,node]:candidate) {
            linked+=node.native!=nullptr;
            sites+=node.callees.size();
            for (auto& dep:node.callees) reverse[dep].insert(id);
        }
        UnorderedSet<String> affected;
        if (!initial) for (auto& id:changed)
            for (auto& caller:reverse[id]) affected.insert(caller);
        callers=affected.size();
        if (save_source) save_source();
        incoming=std::move(reverse);
        live=std::move(candidate);
        bound=linked; edges=sites;
    }
    // No further allocation or validation. The owner is parked outside
    // project callbacks and every function pointer uses its stable thunk.
    // Redirect the whole batch before destroying any replaced RX image.
    batch.committed=true;
    pinned+=batch.bytes;
    retained=bytes+batch.bytes;
    for (auto& write:writes) *write.binding->cell=write.address;
    for (auto& write:writes) {
        auto& old=images[write.binding->slot];
        if (old) {
            ++retired;
            retired_literals+=old->literals;
            local_bytes-=old->literals;
        } else ++active_images;
        local_bytes+=write.page->literals;
        old.swap(write.page);
    }
    published=writes.size();
    initial=false;
}
