// Included by FTLC x64 after its function key and relocation types are defined.
// The native linker builds this catalog itself. No executable input or symbol
// manifest is accepted from the controller.
namespace Project {
struct Location {
    String file;
    u32 line=0;
};
Location locate(Function* f) {
    const char* path=nullptr;
    u32 line=0;
    if (!f->decl_line || !diag_line_file(f->decl_line,&path,&line) || !path) return {};
    StringView s=path;
    for (auto prefix : {StringView("cpp/src/"),StringView("cpp/include/")}) {
        auto pos=s.rfind(prefix);
        if (pos!=StringView::npos) return {String(s.substr(pos)),line};
    }
    return {};
}
String normalized(String name) {
    // The extra compiler TU changes the numeric ids of anonymous namespaces.
    for (StringView mark: {StringView("(anonymous"),StringView("__lambda")}) {
        usize at=0;
        while ((at=name.find(mark,at))!=String::npos) {
            at+=mark.size();
            auto end=at;
            while (end<name.size() && name[end]>='0' && name[end]<='9') ++end;
            name.erase(at,end-at);
        }
    }
    return name;
}
u64 signature(const Function& f) {
    String s=normalized(f.name)+"|"+normalized(f.project_type);
    auto put=[&](u64 n){s.append(reinterpret_cast<const char*>(&n),8);};
    put(f.exc_entry_clear); put(f.keeps_exc_flag); put(f.exc_always);
    put(u8(f.ret_ty)); put(f.sret_size); put(f.ret_align); put(f.reg_ret); put(f.ret_bool);
    for (auto x:f.params) put(u8(x));
    put(f.ret_pieces.size());
    for (auto x:f.ret_pieces) {put(x.offset);put(u8(x.mem));put(x.sign);}
    put(f.arg_pieces.size());
    for (auto x:f.arg_pieces) {put(x.param);put(x.align);put(x.p.offset);put(u8(x.p.mem));put(x.p.sign);}
    return fnv1a(s);
}
u64 data_key(const Global& g,bool tls) {
    String s=normalized(g.name);
    // FTLC numbers local statics and their once guards in program order.
    // Their owning function, relocation site and type still have to match.
    auto end=s.ends_with(".guard")?s.size()-6:s.size();
    auto pos=end;
    while (pos && s[pos-1]>='0' && s[pos-1]<='9') --pos;
    if (pos && pos<end && s[pos-1]=='.') s.erase(pos,end-pos);
    return fnv1a(s) ^ (u64(g.size)<<23) ^ (u64(g.align)<<7) ^ (u64(g.tls)<<1) ^ tls;
}
u64 code_shape(const FuncCode& c) {
    return fnv1a(StringView(reinterpret_cast<const char*>(c.a.code.data()),c.a.code.size()));
}

constexpr u64 magic=0x525554495346544DUL;
constexpr usize header=3;
// IR globals store their size in bytes as u32. The host also checks this
// upper bound before consuming a single count supplied by the linker.
constexpr usize max_words=0xffffffffUL/8;
struct Entry { Function* fn; u64 original; Location loc; };
inline Vec<Entry> entries;
inline i32 catalog=-1;

void dispatch(Image& img,Module& m) {
    for (usize i=0;i<m.globals.size();++i)
        if (m.globals[i].name=="rutis_project_table") catalog=i32(i);
    if (catalog<0) return;
    const i32 anchor=catalog;
    catalog=i32(m.globals.size());
    m.globals.emplace_back();
    auto& pointer=m.globals[anchor];
    if (pointer.size!=8 || pointer.tls || pointer.readonly || !pointer.relocs.empty())
        fatal("rutis: invalid project catalog pointer");
    pointer.zero=false;
    pointer.data.resize(8,0);
    pointer.relocs.push_back({0,-1,catalog,0});
    usize words=header+1+project_exceptions.size();
    // A normal indirect native tail call through a writable data slot. All
    // ordinary callers and function-pointer tables link to this stable entry.
    for (auto* f:m.funcs) {
        auto loc=locate(f);
        if (loc.file.empty() || f->text_pos<0 || f->is_runtime) continue;
        const auto& code=*static_cast<FuncCode*>(f->code);
        // One slot, seven attributes, then each call and data relocation.
        words+=8+2*(code.calls.size()+code.abs.size());
        if (words>max_words) fatal("rutis: project catalog exceeds IR global size");
        entries.push_back({f,u64(f->text_pos),std::move(loc)});
        f->text_pos=img.a.pos();
        img.a.byte(0xff); img.a.byte(0x25);
        img.link.relocs.push_back({u32(img.a.pos()),RelocKind::Rel32,false,catalog,i64(8*(header+entries.size()-1))});
        img.a.u32le(0);
    }
    auto& table=m.globals[catalog];
    table.name=".rutis.dispatch";
    table.align=8;
    table.zero=false;
    table.data.resize(words*8,0);
    table.size=u32(table.data.size());
    std::fprintf(stderr,"ftlc: %zu project entries, %zu catalog words\n",entries.size(),words);
}
template<class At>
void manifest(Module& m,u64 text,const Vec<u64>& globals,u64 tcb,At at) {
    if (catalog<0) return;
    const auto& g=m.globals[catalog];
    const usize capacity=g.data.size()/8;
    if (!globals[catalog] || g.zero || g.readonly || capacity<=header+entries.size())
        fatal("rutis: missing writable dispatch storage");
    auto* words=reinterpret_cast<u64*>(at(globals[catalog]));
    words[0]=magic; words[1]=entries.size(); words[2]=capacity;
    usize n=header+entries.size(), index=header;
    auto add=[&](u64 x) {
        if (n>=capacity) fatal("rutis: project manifest overflow");
        words[n++]=x;
    };
    add(project_exceptions.size());
    for (const auto& name:project_exceptions) add(fnv1a(name));
    for (auto& e:entries) {
        auto& f=*e.fn;
        const auto& c=*static_cast<FuncCode*>(f.code);
        words[index++]=text+e.original;
        add(fnv1a(e.loc.file)); add(e.loc.line); add(signature(f)); add(code_shape(c));
        add(text+f.text_pos); add(c.calls.size());
        for (auto call:c.calls) {
            add(signature(*call.target));
            auto addr=call.table ? call.target->table_pos : call.target->text_pos;
            add(addr<0 ? 0 : text+addr);
        }
        add(c.abs.size());
        for (auto r:c.abs) {
            if (r.is_string || r.code || r.local || r.pool || usize(r.index)>=globals.size()) {
                add(0); add(0);
            } else {
                auto& global=m.globals[r.index];
                add(data_key(global,r.tls)); add(globals[r.index]-(r.tls?tcb:0));
            }
        }
    }
    if (n!=capacity) fatal("rutis: inconsistent project catalog size");
}

#ifdef RUTIS_ENGINE
#include "incremental.inc"
#endif
} // namespace Project
