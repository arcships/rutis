    // Native AAPCS64 on both hosts. Emit only direct callees and immutable literals.
    if (m.host_exports.size()!=1 || m.host_exports[0].second!="rutis_entry")
        fatal("rutis: expected one entry");
    Function* root=m.host_exports[0].first;
    if (root->params.size()!=4 || root->ret_ty!=Ty::I64)
        fatal("rutis: unexpected entry signature");
    // FTLC ir/host_names.cpp widens i32 parameters in the A64 export wrapper.
    for (Ty t : root->params)
        if (t!=Ty::I64) fatal("rutis: unexpected entry parameter");
    A64Asm image;
    Vec<Function*> work{root};
    Vec<CallFix> calls;
    Vec<DataFix> data;
    for (usize n=0; n<work.size(); ++n) {
        Function* f=work[n];
        if (f->text_pos>=0) continue;
        f->text_pos=i64(image.pos());
        auto binding=m.host_imports.find(f);
        if (binding!=m.host_imports.end() && binding->second.first=="*" &&
            binding->second.second=="rutis_module_dispatch" && f->params.size()==7) {
            // Shift the six integer/pointer arguments down past the callback address.
            image.ins(mov_reg(1,16,0));
            for (u32 i=0; i<6; ++i) image.ins(mov_reg(1,i,i+1));
            image.ins(br(16));
            continue;
        }
        if (f->is_runtime || f->undefined || !f->code || !f->fnptr_table.empty())
            fatal("rutis: unsupported call to '{}'", f->name);
        auto& fc=*static_cast<FuncCode*>(f->code);
        if (!fc.code_words.empty() || fc.a.code.empty()) fatal("rutis: unsupported code relocation");
        const u32 base=u32(image.pos());
        for (auto c:fc.calls) {
            if (!c.target || c.at>=fc.a.pos() || c.at%4) fatal("rutis: invalid call");
            calls.push_back({base+c.at,c.target});
            work.push_back(c.target);
        }
        for (auto d:fc.data) {
            if (d.at>=fc.a.pos() || d.at%4) fatal("rutis: invalid data fixup");
            if (!d.is_string && d.index<0) d.index=f->local_const_globals.at(-1-d.index);
            d.at+=base;
            data.push_back(d);
        }
        for (u32 word:fc.a.code) image.ins(word);
        if (image.pos()>64*1024*1024) fatal("rutis: module too large");
    }
    for (auto c:calls) {
        i64 delta=c.target->text_pos-i64(c.at);
        image.code[c.at/4] |= u32(delta>>2)&0x3ffffff;
    }
    while (image.pos()%16) image.ins(nop());
    Vec<u8> bytes;
    UnorderedMap<i64,usize> offsets;
    for (const auto& d:data) {
        auto& word=image.code[d.at/4];
        i64 key=d.is_string ? d.index : -1-i64(d.index);
        if (d.index<0) fatal("rutis: invalid literal");
        if (!offsets.contains(key)) {
            while (bytes.size()%16) bytes.push_back(0);
            offsets[key]=image.pos()+bytes.size();
            if (d.is_string) {
                if (usize(d.index)>=m.strings.size()) fatal("rutis: unknown string");
                for (char c:m.strings[d.index]) bytes.push_back(u8(c));
                bytes.push_back(0);
            } else {
                if (usize(d.index)>=m.globals.size()) fatal("rutis: unknown global");
                auto& g=m.globals[d.index];
                if (!g.readonly || g.tls || g.data.size()!=g.size || !g.size || g.size>16)
                    fatal("rutis: only numeric literals are supported");
                for (u8 c:g.data) bytes.push_back(c);
            }
        }
        i64 target=i64(offsets[key])+d.addend;
        if (target<0 || u64(target)>=image.pos()+bytes.size()) fatal("rutis: literal out of bounds");
        if (d.kind==RelocKind::A64AdrPage21) {
            i64 pages=(target>>12)-i64(d.at>>12);
            word|=u32(pages&3)<<29 | (u32(pages>>2)&0x7ffff)<<5;
        } else if (d.kind==RelocKind::A64Lo12) {
            u32 scale=a64_lo12_scale(word);
            if (target&((1u<<scale)-1)) fatal("rutis: misaligned literal");
            word|=u32((target&4095)>>scale)<<10;
        } else fatal("rutis: unsupported data relocation");
    }
    write_output_file(path,{StringView("RUTIS-A1",8), StringView(reinterpret_cast<const char*>(image.code.data()),image.pos()),
                            StringView(reinterpret_cast<const char*>(bytes.data()),bytes.size())},false);
    return;
