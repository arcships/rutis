// The first two 32-bit arguments carry a pointer to the host call frame.
// Walk direct calls only. Never bring in EXE startup, TLS attachment or the CRT.

    if (m.host_exports.size() != 1 || m.host_exports[0].second != "rutis_entry")
        fatal("rutis: export exactly one function named rutis_entry");
    auto& [entry, name] = m.host_exports[0];
    if (entry->params.size() != 4 || entry->ret_ty != Ty::I64)
        fatal("rutis: expected i64(i32,i32,i32,i32)");
    for (Ty t : entry->params)
        if (t != Ty::I32) fatal("rutis: expected i64(i32,i32,i32,i32)");
    img.link.exports.push_back({name, u32(img.a.pos())});
    host_callback(img.a, entry->params, entry, nullptr, nullptr, false,
                  [&](Function* g) { img.add_call(img.a.call(), g); });
    const usize first_pool = m.globals.size();
    for (usize k = 0; k < img.link.relocs.size(); ++k) {
        auto r = img.link.relocs[k];
        if (r.kind == RelocKind::Rel32) continue;
        if (r.kind != RelocKind::CallRel32 || !r.func)
            fatal("rutis: only relative calls within the module are supported");
        Function* f = r.func;
        if (f->text_pos >= 0) continue;
        auto binding=m.host_imports.find(f);
        if (binding!=m.host_imports.end() && binding->second.first=="*" && binding->second.second=="rutis_module_dispatch") {
            f->text_pos=i64(img.a.pos());
            Span<const Ty> args(f->params.data(),f->params.size());
            host_call(img.a,args.subspan(1),f->ret_ty,f->ret_bool);
            continue;
        }
        if (f->is_runtime || f->undefined || !f->code)
            fatal("rutis: runtime or external call to '{}'", f->name);
        auto& body = *static_cast<FuncCode*>(f->code);
        for (const auto& fix : body.abs)
            if (!fix.rel || (!fix.is_string && !fix.pool) || fix.tls || fix.local || fix.code || fix.image)
                fatal("rutis: only string and numeric literals are supported as data");
        if (!body.asm_calls.empty() || !f->fnptr_table.empty())
            fatal("rutis: unsupported data, table or assembly reference in '{}'", f->name);
        img.append(f, body);
    }
    if (img.a.pos() >= 0x7fffffff) fatal("rutis: module too large");
    // Only compiler-created constants may enter the immutable data section.
    for (const auto& r : img.link.relocs) {
        if (r.kind != RelocKind::Rel32 || r.is_string) continue;
        if (usize(r.index) < first_pool || usize(r.index) >= m.globals.size())
            fatal("rutis: unexpected pool relocation");
        const auto& g = m.globals[r.index];
        if (!g.readonly || (g.align != 8 && g.align != 16) || g.data.size() != g.align)
            fatal("rutis: invalid numeric literal");
        while (img.a.pos() % g.align) img.a.byte(0);
        i64 delta = i64(img.a.pos()) + r.addend - i64(r.at + 4);
        if (!fits_i32(delta)) fatal("rutis: literal out of range");
        img.a.patch32(r.at, u32(delta));
        for (u8 c : g.data) img.a.byte(c);
    }

    for (const auto& r : img.link.relocs) {
        if (r.kind == RelocKind::CallRel32) {
            img.a.patch32(r.at, u32(r.func->text_pos - i64(r.at + 4)));
            continue;
        }
        if (!r.is_string && r.kind == RelocKind::Rel32) continue;
        if (!r.is_string || r.kind != RelocKind::Rel32 || usize(r.index) >= m.strings.size())
            fatal("rutis: unexpected data relocation");
        const auto& literal = m.strings[r.index];
        i64 delta = i64(img.a.pos()) + r.addend - i64(r.at + 4);
        if (!fits_i32(delta)) fatal("rutis: literal out of range");
        img.a.patch32(r.at, u32(delta));
        for (char c : literal) img.a.byte(u8(c));
        img.a.byte(0);
    }

    write_output_file(path, {StringView("RUTIS-X2",8), StringView(reinterpret_cast<const char*>(img.a.code.data()), img.a.code.size())}, false);
    return;
