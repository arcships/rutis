// FTLC small code model. The host and its private JIT arena must both be
// reachable by signed 32-bit relocations. A committed page is never writable
// and executable at the same time. No other process is involved.
#define WIN_IMPORT(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN_IMPORT(VirtualAlloc) void* alloc_pages(void*,u64,unsigned,unsigned);
WIN_IMPORT(VirtualFree) int free_pages(void*,u64,unsigned);
WIN_IMPORT(VirtualProtect) int protect_pages(void*,u64,unsigned,unsigned*);
WIN_IMPORT(FlushInstructionCache) int flush_pages(void*,const void*,u64);
WIN_IMPORT(GetCurrentProcess) void* current_process();
#undef WIN_IMPORT

struct Page {
    u8* memory=nullptr;
    usize used=0, literals=0;
    inline static usize release_errors=0;
    // Single linker thread. Revisit freed low addresses, including after
    // a failed batch. A monotonic hint exhausts rel32 space in a long run.
    inline static u64 hint=0x10000000;
    ~Page(){
        if (!memory) return;
        if (!free_pages(memory,0,0x8000)) {++release_errors;return;}
        hint=std::min(hint,reinterpret_cast<u64>(memory));
    }
    void allocate(usize size) {
        size=(size+4095)&~usize(4095);
        for (u64 addr=hint;addr+size<0x78000000;addr+=65536) {
            memory=static_cast<u8*>(alloc_pages(reinterpret_cast<void*>(addr),size,0x3000,4));
            if (!memory) continue;
            used=size;
            hint=addr+((size+65535)&~usize(65535));
            return;
        }
        throw std::runtime_error("rebuild-required JIT address space");
    }
    void seal(bool executable=true) {
        unsigned was=0;
        if (!protect_pages(memory,used,executable ? 0x20 : 2,&was) ||
            (executable && !flush_pages(current_process(),memory,used)))
            throw std::runtime_error("JIT protection failed");
    }
};
#include "literals.inc"
inline usize retained=0;
inline Vec<Unique<Page>> images;
// Project static destructors may run after these registries are destroyed.
// Only the final live mappings transfer to OS process teardown.
struct LastMappings {
    ~LastMappings() {
        for (auto& p:images) if (p) p->memory=nullptr;
        for (auto& [key,p]:pins) p->memory=nullptr;
    }
};
inline LastMappings last_mappings;
inline UnorderedMap<u64,u64> runtime_targets,global_targets;
void remember(UnorderedMap<u64,u64>& map,u64 id,u64 addr) {
    if (!id) return;
    if (map.contains(id) && map.at(id)!=addr) addr=0;
    map[id]=addr;
}
u64 resolve(const UnorderedMap<u64,u64>& map,u64 key,const String& name) {
    auto it=map.find(key);
    if (it==map.end() || !it->second) throw std::runtime_error("rebuild-required unresolved symbol "+name);
    return it->second;
}

u64 link_body(Module& m,Function& f,const FuncCode& c,const Node& node,Page& page,PinBatch& batch) {
    const auto& b=*node.native;
    if (!c.asm_calls.empty() || c.entry>=c.a.code.size() || f.align>4096)
        throw std::runtime_error("rebuild-required native layout");
    Vec<u8> bytes(c.a.code.data(),c.a.code.data()+c.a.code.size());
    auto local=classify_literals(f);
    Vec<usize> offsets;
    Vec<u64> fixed;
    for (auto& r:c.abs) {
        usize off=0;
        u64 pin=0;
        if (r.is_string && (!local.contains(r.index) || !local.at(r.index))) {
            pin=batch.intern(m.strings.at(r.index));
        } else if (r.is_string || r.local || r.pool) {
            bytes.resize((bytes.size()+15)&~usize(15));
            off=bytes.size();
            if (r.is_string) {
                auto& s=m.strings.at(r.index);
                bytes.insert(bytes.end(),s.begin(),s.end());
                bytes.push_back(0);
                page.literals+=s.size()+1;
            } else if (r.local) {
                const auto& v=m.globals.at(f.local_const_globals.at(r.index)).data;
                bytes.insert(bytes.end(),v.begin(),v.end());
            } else {
                auto req=c.pool.at(r.index);
                if (req.kind>PoolReq::F32) throw std::runtime_error("rebuild-required vector mask");
                bytes.resize(off+8);
                std::memcpy(bytes.data()+off,&req.bits,8);
            }
        }
        offsets.push_back(off);
        fixed.push_back(pin);
    }
    page.allocate(bytes.size());
    auto base=reinterpret_cast<u64>(page.memory);
    auto patch=[&](usize at,i64 value) {
        if (at+4>c.a.code.size() || !fits_i32(value)) throw std::runtime_error("JIT relocation out of range");
        i32 v=i32(value);
        std::memcpy(bytes.data()+at,&v,4);
    };
    for (usize i=0;i<c.calls.size();++i) {
        auto& jump=c.calls[i];
        u64 target=0;
        if (!initial && (jump.target->name=="rutis_project_tick" || jump.target->name=="rutis_project_start" ||
                         jump.target->name=="rutis_project_command" || jump.target->name=="rutis_project_input"))
            throw std::runtime_error("rebuild-required project control call");
        auto key=signature(*jump.target);
        auto callee=ids.find(jump.target);
        if (!jump.table && callee!=ids.end()) {
            auto* dst=(project_fragment? live : candidate).at(callee->second).native;
            if (dst) target=dst->address;
        }
        if (!target && node.original_calls && i<b.calls.size() && key==b.calls[i].first)
            target=b.calls[i].second;
        if (!target && !jump.table && callee==ids.end()) target=resolve(runtime_targets,key,jump.target->name);
        if (!target) throw std::runtime_error("rebuild-required unresolved call "+jump.target->name);
        if (initial && target!=b.calls.at(i).second)
            throw std::runtime_error("callee binding mismatch "+jump.target->name);
        patch(jump.at,jump.table ? i64(target) : i64(target-base-jump.at-4));
    }
    for (usize i=0;i<c.abs.size();++i) {
        auto& r=c.abs[i];
        i64 addr=0;
        if (fixed[i]) addr=i64(fixed[i]);
        else if (offsets[i] || r.code) addr=i64(base+offsets[i]);
        else {
            // Global order is verified on every pass. Equal spellings in
            // separate functions must not alias one another's static data.
            auto id=(u64(r.index)+1)*2+r.tls;
            addr=i64(resolve(global_targets,id,m.globals.at(r.index).name));
            if (initial && (data_key(m.globals.at(r.index),r.tls)!=b.data.at(i).first || u64(addr)!=b.data.at(i).second))
                throw std::runtime_error("data binding mismatch "+m.globals.at(r.index).name);
        }
        patch(r.at,addr+r.addend-(r.rel ? i64(base+r.at+4) : 0));
    }
    std::memcpy(page.memory,bytes.data(),bytes.size());
    page.seal();
    return base+c.entry;
}
