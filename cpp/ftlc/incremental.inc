// Only the private Rutis worker protocol accepts native fragments, from the
// same running host. Unrelated command-line builds never read adjacent files.
namespace Ftl::RutisCache {
using namespace IR;
static bool requested=false,active=false;
static Mutex lock;
static usize hits=0,generated=0;
static constexpr usize limit=1024*1024;
static constexpr const char* version="@WORKER_ID@";
static String next;
struct Entry { String key,bytes; };
static Vec<Entry> previous;

static void put(String& dst,u64 word) {
    dst.append(reinterpret_cast<const char*>(&word),sizeof(word));
}
static bool part(const String& src,usize& pos,String& out) {
    if (src.size()-pos<sizeof(u64)) return false;
    u64 size=0;
    std::memcpy(&size,src.data()+pos,sizeof(size));
    pos+=sizeof(size);
    if (!size || size>src.size()-pos) return false;
    out=src.substr(pos,size);
    pos+=size;
    return true;
}
static void begin(const String& path) {
    if (!requested) return;
    auto* file=std::fopen((path+".prev").c_str(),"rb");
    if (!file) return;
    active=true;
    next=version;
    String input(limit+1,'\0');
    auto n=std::fread(input.data(),1,input.size(),file);
    std::fclose(file);
    input.resize(n);
    if (n>limit || !input.starts_with(version)) return;
    usize pos=next.size();
    while (pos<n) {
        Entry e;
        if (!part(input,pos,e.key) || !part(input,pos,e.bytes) || previous.size()>=512) {
            previous.clear();
            return;
        }
        previous.push_back(std::move(e));
    }
}
static void finish(const String& path) {
    if (!active) return;
    if (auto* file=std::fopen((path+".cache").c_str(),"wb")) {
        std::fwrite(next.data(),1,next.size(),file);
        std::fclose(file);
    }
    if (auto* file=std::fopen((path+".stats").c_str(),"wb")) {
        std::fprintf(file,"%zu %zu\n",hits,generated);
        std::fclose(file);
    }
}
// Closed subset with no calls, symbolic addresses, relocations, pooled
// constants or other functions affecting selection. Compare the entire IR.
static String keyOf(const Function& f) {
    if (!active || f.blocks.size()!=1 || f.is_runtime || f.c_runtime || f.fnptr_thunk ||
        f.naked_asm || f.profiled || f.reg_ret || f.exc_entry_clear || f.dispatch_targets ||
        !f.calls.empty() || !f.local_consts.empty() || !f.fnptr_table.empty() ||
        f.blocks[0]->insts.size()>256 || f.name.size()>4096) return {};
    String key;
    put(key,f.name.size());
    key+=f.name;
    put(key,f.target_isa);put(key,f.low_isa);put(key,f.attrs);put(key,f.align);
    put(key,f.avx512_target);put(key,f.no_popcnt);put(key,f.raises_isa);
    put(key,u8(f.ret_ty));put(key,f.params.size());
    for (auto t:f.params) put(key,u8(t));
    for (const auto* i:f.blocks[0]->insts) {
        switch (i->op) {
        case Op::Arg:case Op::Const:case Op::Add:case Op::Sub:case Op::Mul:
        case Op::And:case Op::Or:case Op::Xor:case Op::Neg:case Op::Not:
        case Op::SExt:case Op::ZExt:case Op::Trunc:case Op::Ret:break;
        default:return {};
        }
        if (i->ty>Ty::I64 || i->dead || i->int_addr || i->call_copy || i->musttail) return {};
        put(key,u8(i->op));put(key,u8(i->ty));put(key,u8(i->mem));put(key,i->mem_signed);
        put(key,i->id);put(key,i->imm);put(key,i->nsw);put(key,i->boolean);
        put(key,i->inbounds);put(key,i->unpredictable);put(key,i->align_log);
        put(key,i->ops.size());
        for (auto* v:i->ops) {
            if (!v) return {};
            put(key,v->id);
        }
    }
    return key;
}
static usize recorded=0;
static void remember(const String& key,const char* bytes,usize n) {
    if (!n || recorded>=512 || next.size()+16+key.size()+n>limit) return;
    ++recorded;
    put(next,key.size());next+=key;
    put(next,n);next.append(bytes,n);
}
template<class T> static bool restore(const String& key,T& code) {
    if (!active) return false;
    Guard guard(lock);
    if (!key.empty()) for (const auto& e:previous) {
        if (!rutis_checked::reusable(e.key==key,!key.empty(),0,e.bytes.size()%sizeof(*code.data())==0)) continue;
        code.resize(e.bytes.size()/sizeof(*code.data()));
        std::memcpy(code.data(),e.bytes.data(),e.bytes.size());
        remember(key,e.bytes.data(),e.bytes.size());
        ++hits;
        return true;
    }
    ++generated;
    return false;
}
template<class T> static void save(const String& key,const T& code) {
    if (key.empty()) return;
    Guard guard(lock);
    remember(key,reinterpret_cast<const char*>(code.data()),code.size()*sizeof(*code.data()));
}
}
