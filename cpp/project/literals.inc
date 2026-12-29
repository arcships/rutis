// A literal can live on a replaceable page only if *all* uses of this
// relocation index consume the bytes before the current host call returns.
// Never infer non-capture from a mutable Rutis callee or its name.
bool local_literal(const UseLists& uses,Inst* literal) {
    Vec<Inst*> work={literal};
    UnorderedSet<Inst*> seen;
    while (!work.empty()) {
        auto* v=work.back();
        work.pop_back();
        if (!seen.insert(v).second) continue;
        for (auto* u:uses.of(v)) {
            if (u->op==Op::Load || is_int_compare(u->op)) continue;
            if (u->op==Op::Copy || u->op==Op::Phi || u->op==Op::Select ||
                u->op==Op::Add || u->op==Op::Sub) {
                work.push_back(u);
                continue;
            }
            if (u->op==Op::Call && u->callee && u->callee->is_runtime &&
                u->ops.size()>=2 && u->ops[1]==v && u->ops[0]!=v) {
                const auto& name=u->callee->name;
                // FTLC 0.4.27 rt/runtime/string.c copies or compares
                // parameter 1. No address is returned or stored.
                if ((u->ops.size()==2 && (name=="__ftl_str_set_cstr" || name=="__ftl_str_append_cstr")) ||
                    (u->ops.size()==3 && u->ops[2]!=v && (name=="__ftl_str_set" ||
                      name=="__ftl_str_append_raw" || name=="__ftl_str_eq_raw"))) continue;
            }
            if (u->op!=Op::Store || u->ops[1]!=v || u->ops[0]->op!=Op::Alloca) return false;
            // Accept a private spill only if nothing can observe the slot
            // except direct loads and stores. Follow every reload.
            auto* slot=u->ops[0];
            for (auto* access:uses.of(slot)) {
                if (access->op==Op::Load) work.push_back(access);
                else if (access->op!=Op::Store || access->ops[0]!=slot || access->ops[1]==slot)
                    return false;
            }
        }
    }
    return true;
}
UnorderedMap<i32,bool> classify_literals(Function& f) {
    UnorderedMap<i32,bool> result;
    UseLists uses;
    for (auto* i:insts_of(f)) if (i->op==Op::StrAddr) {
        if (uses.empty()) uses.build(f);
        i32 k=i32(i->imm);
        if (!result.contains(k)) result[k]=true;
        if (result[k] && !local_literal(uses,i)) result[k]=false;
    }
    return result;
}

// Escaping or opaque literals need stable addresses, including interior
// pointers and data with embedded NULs. Share by complete byte content.
// Stage new pins transactionally and discard them on any failed link.
constexpr usize image_limit=64UL<<20;
inline UnorderedMap<String,Unique<Page>> pins;
inline usize pinned=0, retired=0, retired_literals=0, local_bytes=0, active_images=0;
struct PinBatch {
    Vec<String> added;
    usize bytes=0;
    bool committed=false;
    ~PinBatch() {
        if (!committed) for (auto& k:added) pins.erase(k);
    }
    u64 intern(const String& key) {
        auto it=pins.find(key);
        if (it!=pins.end()) return reinterpret_cast<u64>(it->second->memory);
        if (pinned+bytes+key.size()+1>image_limit)
            throw std::runtime_error("rebuild-required JIT memory limit");
        auto page=std::make_unique<Page>();
        page->allocate(key.size()+1);
        std::memcpy(page->memory,key.c_str(),key.size()+1);
        page->seal(false);
        auto result=reinterpret_cast<u64>(page->memory);
        bytes+=page->used;
        added.push_back(key);
        pins.emplace(key,std::move(page));
        return result;
    }
};
