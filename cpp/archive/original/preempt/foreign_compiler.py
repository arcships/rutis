"""FTLC Win64 backend extension for imported calls from managed plugin code."""


def patch(src, change):
    # Mark direct calls after parallel lowering, before inlining can obscure
    # their source. Never classify the scheduler's own imports as plugin calls.
    change(src/"ir/ir.h","    bool rutis_user = false;",
           "    bool rutis_user = false;\n    bool rutis_import = false;")
    change(src/"ir/lower.cpp","        if (!undefined_vars.empty() && opts.link)",
           """        if (std::getenv("RUTIS_FTLC_ADAPTIVE"))
            for (auto* caller:mod.funcs) if (caller->rutis_user)
                for (auto* b:caller->blocks) for (auto* i:b->insts)
                    if (i->op==Op::Call && i->callee && mod.host_imports.contains(i->callee))
                        i->callee->rutis_import=true;
        if (!undefined_vars.empty() && opts.link)""")
    win=src/"arch/x64/win64.h"
    change(win,"bool is_bool, bool import = false) {",
           "bool is_bool, bool import = false, Image* image=nullptr, Function* bridge=nullptr, u32 import_id=0) {")
    # The existing host thunk has already materialized the argument vector
    # from the FTLC register/stack ABI. Keep it alive on the suspended fiber.
    change(win, "    static constexpr Reg regs[] = {RCX, RDX, R8, R9};\n    for (i32 k = 0; k < min(n, 4); ++k) {",
           """    static constexpr Reg regs[] = {RCX, RDX, R8, R9};
    if (bridge) {
        // Internal FTLC call: bridge(adapter, argument slots, import id).
        a.byte(0x48), a.byte(0x8D), a.byte(0x3D); // lea rdi,[rip+adapter]
        usize disp=a.pos();
        a.u32le(0);
        a.mov_rr(RSI,RSP,true);
        a.mov_ri(RDX,import_id,false);
        image->add_call(a.call(),bridge);
        if (is_fp(ret)) a.movq_xr(XMM0,RAX);
        a.byte(0xC9), a.byte(0xC3);
        // A regular Win64 callee with one pointer argument. Build an
        // independent home area and stack arguments on the executing thread.
        a.patch32(disp,u32(a.pos()-disp-4));
        a.push(RBP);
        a.mov_rr(RBP,RSP,true);
        a.alu_ri(Alu::Sub,RSP,room,true);
        a.mov_rr(R10,RCX,true);
        for (i32 k=0;k<n;++k) {
            Mem arg{R10,NoReg,1,8*k};
            if (k>=4) {
                a.mov_rm(RAX,arg,true);
                a.mov_mr(Mem{RSP,NoReg,1,8*k},RAX,8);
            } else if (is_fp(args[k])) a.movsd_rm(static_cast<Reg>(XMM0+k),arg);
            else a.mov_rm(regs[k],arg,true);
        }
    } else for (i32 k = 0; k < min(n, 4); ++k) {""")
    change(win, "    if (import) a.u32le(0);",
           "    if (import) a.u32le(0);\n    if (bridge && is_fp(ret)) a.movq_rx(RAX,XMM0);")
    change(win,"    UnorderedMap<String, usize> libraries;", """    UnorderedMap<String, usize> libraries;
    u32 next_import=0;
    UnorderedMap<String,u32> sites;""")
    change(win,"        usize at = host_call(img.a, args, f->ret_ty, f->ret_bool, true), slot = lib.names.size();",
           """        Function* bridge=nullptr;
        u32 site=0;
        if (f->rutis_import) {
            String key=dll;
            for (char& c:key) if (c>='A' && c<='Z') c=char(c+32);
            // System APIs and the existing SQLite adapters have dedicated
            // semantics. Other Win64 library imports use the generic path.
            auto excluded=std::getenv("RUTIS_FTLC_AFFINE");
            bool local=key.starts_with("api-ms-") || key.starts_with("ext-ms-") ||
                (excluded && StringView(excluded).contains(";"+key+";"));
            for (const char* module:{"kernel32.dll","kernelbase.dll","ntdll.dll","user32.dll",
                "gdi32.dll","ole32.dll","oleaut32.dll","combase.dll","advapi32.dll","shell32.dll",
                "msvcrt.dll","ucrtbase.dll","ws2_32.dll","winsqlite3.dll","bcrypt.dll"})
                if (key==module) local=true;
            if (!local) {
                if (args.size()>128) fatal("Rutis foreign adapter exceeds 128 arguments: {}",name);
                // Aliases for one DLL export share one lifetime and policy.
                String symbol=key+"!"+name;
                auto [it,fresh]=sites.emplace(symbol,next_import+1);
                if (fresh) ++next_import;
                site=it->second;
                bridge=find_function(m,"rutis_import_call");
                if (!bridge) fatal("missing Rutis Win64 import bridge");
                if (std::getenv("RUTIS_FTLC_AUDIT"))
                    std::fprintf(stderr,"rutis isolated %s!%s\\n",dll.c_str(),name.c_str());
            }
        }
        usize at = host_call(img.a, args, f->ret_ty, f->ret_bool, true,&img,bridge,site), slot = lib.names.size();""")
