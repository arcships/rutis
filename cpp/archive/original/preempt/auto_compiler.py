"""Automatic scheduling policy on top of the FTLC x64 interrupt runtime."""
from pathlib import Path

HERE = Path(__file__).resolve().parent


def patch(src, change):
    # Ignore the scheduler and the host implementation. Project source and
    # project headers are otherwise discovered from the parser's source map.
    stmts = src/"front/parse_stmts.cpp"
    change(stmts, '    if (!StringView(selected).contains(";"+path+";")) return nullptr;', '''
    if (StringView(selected).contains(";"+path+";")) return nullptr;
    if (const char* base=std::getenv("RUTIS_FTLC_BASE")) {
        auto engine=std::getenv("RUTIS_FTLC_ENGINE_SRC");
        if ((engine && path.starts_with(engine)) || path.starts_with(String(base)+"/resident/") ||
            path.starts_with(String(base)+"/src/") || path.starts_with(String(base)+"/include/"))
            return nullptr;
    }''')
    change(stmts, '"rutis_ftlc_poll_cancel" : "rutis_ftlc_poll"',
           '"rutis_ftlc_poll_cancel" : "rutis_ftlc_auto_poll"')

    # Preserve a loop's own boundary through inlining. A caller that also
    # performs I/O must not hide a pure loop from the late IR pass.
    change(stmts,"    const auto hook = interner().intern(unwind ?",
           """    if (!unwind && !fn_->always_inline) fn_->attrs |= FnAttr::NoInline;
    const auto hook = interner().intern(unwind ?""")
    lower = src/"ir/lower.cpp"
    change(lower,'    Inst* var_addr(const Var* v) {',r'''
    Func* rutis_hook(StringView name) {
        for (auto* fn:prog_.funcs)
            if (fn->body && interner().name(fn->name)==name) return fn;
        fatal("missing FTLC scheduler hook {}",name);
    }
    void rutis_pin() {
        emit(Op::Call,Ty::None)->callee=func_of(rutis_hook("__ftl_rutis_pin"));
    }
    Inst* var_addr(const Var* v) {
        if (v->tls && !src_->runtime && !interner().name(v->name).starts_with("__ftl_exc_")
            && std::getenv("RUTIS_FTLC_AUTO") && f_->rutis_user) rutis_pin();''')
    change(src/"ir/ir.h", "    bool rutis_compute = false;",
           "    bool rutis_compute = false;\n    bool rutis_user = false;")
    change(lower,'        f->user_body = src->user_def;',r'''
        f->user_body = src->user_def;
        if (const char* base=std::getenv("RUTIS_FTLC_BASE"); base && !src->runtime) {
            const char* file=nullptr;
            u32 line=0;
            if (diag_line_file((src->def_loc.line ? src->def_loc : src->loc).line,&file,&line) && file) {
                String path(file);
                for (auto& c:path) if (c=='\\') c='/';
                const char* excluded=std::getenv("RUTIS_FTLC_SOURCES");
                auto engine=std::getenv("RUTIS_FTLC_ENGINE_SRC");
                f->rutis_user=!path.starts_with(String(base)+"/src/") &&
                    !(engine && path.starts_with(engine)) && !path.starts_with(String(base)+"/resident/") &&
                    !path.starts_with(String(base)+"/include/") &&
                    !(excluded && StringView(excluded).contains(";"+path+";"));
            }
        }''')
    change(lower, "                Function* callee = func_of(terminate ? prog_.uncaught : e->fn);",r'''
                Func* target=terminate ? prog_.uncaught : e->fn;
                if (f_->rutis_user) {
                    auto it=prog_.host_names.find(target);
                    auto symbol=interner().name(target->name);
                    if (it!=prog_.host_names.end() && !target->body) {
                        auto& names=it->second;
                        auto dll=names[0] ? interner().name(names[0]-1) : StringView{};
                        auto api=names[1] ? interner().name(names[1]-1) : symbol;
                        if ((dll=="kernel32.dll" || dll=="KERNEL32.dll") && api=="WaitForSingleObject"
                            && target->ty->params.size()==2 && target->ty->params[0]->size==8
                            && target->ty->params[1]->size==4 && target->ty->base->size==4)
                            target=rutis_hook("__ftl_rutis_wait");
                        else rutis_pin();
                    } else if (symbol.starts_with("pthread_") || symbol=="__ftl_fnptr_raw" ||
                               symbol=="__ftl_self_tp" || symbol=="get_id" ||
                               symbol=="__errno_location" || symbol=="__ftl_thread_atexit") rutis_pin();
                }
                Function* callee = func_of(target);''')
    change(lower,"                if (asm_imm_kind(e->ival) == AsmOp::AsmStmt) return iconst(0, Ty::I64);",
           """                if (f_->rutis_user && (asm_imm_kind(e->ival)==AsmOp::AsmStmt ||
                    asm_imm_kind(e->ival)==AsmOp::ThreadPtr)) rutis_pin();
                if (asm_imm_kind(e->ival) == AsmOp::AsmStmt) return iconst(0, Ty::I64);""")
    # Every loop starts with a real polling fallback. Only remove the
    # nonthrowing placeholder after optimization has exposed a leaf.
    x64 = src/"arch/x64/codegen.cpp"
    change(x64, "    if (f.rutis_compute) {", r'''
    auto poll=[](const Inst* i) {
        return i->op==Op::Call && i->callee && i->callee->name=="rutis_ftlc_auto_poll"
            && i->ops.empty() && i->ty==Ty::None;
    };
    bool candidate=false;
    for (auto* block:f.blocks)
        for (auto* i:block->insts) if (poll(i)) candidate=true;
    f.rutis_compute=candidate && !f.blocks.empty() && !f.avx512_target &&
        !f.calls_setjmp && f.fnptr_table.empty();
    if (candidate) {''')
    change(x64, 'if (i->op==Op::Call || (i->op==Op::Syscall && !is_asm(i,AsmOp::AtomicLoad)))',
           '''if ((i->op==Op::Call && !poll(i)) ||
                    (i->op==Op::GlobalAddr && i->imm>=0 && m_->globals[i->imm].tls) ||
                    (i->op==Op::Syscall && !is_asm(i,AsmOp::AtomicLoad)))''')
    change(x64,'        if (std::getenv("RUTIS_FTLC_AUDIT")) std::fprintf(stderr,"rutis leaf',
           '''        // The PE range table has 256 entries. Excess functions retain their polls.
        static std::atomic<unsigned> slots{0};
        if (f.rutis_compute && slots.fetch_add(1)>=256) f.rutis_compute=false;
        if (f.rutis_compute)
            for (auto* block:f.blocks)
                for (usize k=block->insts.size(); k-->0;)
                    if (poll(block->insts[k])) block->erase_at(k);
        if (std::getenv("RUTIS_FTLC_AUDIT")) std::fprintf(stderr,"rutis leaf''')
    change(x64, "        if (link.debug || link.symbols || !f->fnptr_table.empty()",
           "        if (f->rutis_compute || link.debug || link.symbols || !f->fnptr_table.empty()")
    change(x64, "    if (!r || r->dbg) return false;", "    if (!r || r->dbg || rep.rutis_compute) return false;")
    change(x64, "        img.append(f,machine);",
           '''        if (f->rutis_compute && !f->rutis_bytes)
            fatal("automatic leaf acquired a backend call: {}",f->name);
        img.append(f,machine);''')

    threads = src/"rt/prelude/threads.hpp"
    change(threads, "inline bool __ftl_mutex_lock_ns(int* m, long ns) {",
           "inline bool __ftl_mutex_lock_ns(int* m, long ns) { __ftl_rutis_pin();")
    for op in ("lock", "try_lock"):
        token = ("void" if op=="lock" else "bool")+" "+op+"() {\n    void* me = __ftl_self_tp();"
        change(threads,token,token.replace("void* me", "__ftl_rutis_pin(); void* me"))
    win = src/"rt/os/windows.c"
    change(win, "static int __ftl_rutis_allowed(unsigned long pc) {",
           (HERE/"io_hooks.inc").read_text(encoding="utf8")+"\nstatic int __ftl_rutis_allowed(unsigned long pc) {")
    change(win,"static long __ftl_win_read(long fd, long p, long n, long off) {",
           """static __thread int (*__ftl_rutis_position)(int,void*,void*,int,long);
static long __ftl_win_read(long fd, long p, long n, long off) {""")
    for op, write in [("read",0),("write",1)]:
        marker = "  if (!n) return 0;"
        start = f"static long __ftl_win_{op}(long fd, long p, long n, long off) {{"
        body = win.read_text(encoding="utf8").split(start,1)[1].split(marker,1)[0]
        original = start+body+marker
        change(win,original,original+f"""
  if (off>=0 && f->kind==__FTL_FILE && __ftl_rutis_position) {{
    __ftl_win_touch(p,(unsigned long)n);
    int value=__ftl_rutis_position({write},f->h,(void*)p,(int)__ftl_win_len(n),off);
    if (value!=-2) return value<0 ? __ftl_win_fail() : value;
  }}""")
    for op, write in [("recv",0),("send",1)]:
        marker = "  int r = __ws2_"+("sendto" if write else "recvfrom")+"("
        change(win, marker, f'''  int r = -2;
  if (!a && !(f->flags & 04000) && !(flags & ~0x4000L) && n>0 && __ftl_rutis_io)
    r = __ftl_rutis_io({write},f->h,(void*)p,(int)__ftl_win_len(n));
  if (r == -2) r = __ws2_'''+("sendto" if write else "recvfrom")+"(")
