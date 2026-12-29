"""Windows x64 FTLC extension for the asynchronous scheduler."""
from pathlib import Path

HERE = Path(__file__).resolve().parent


def patch(src, change):
    # A GlobalAddr can be hoisted across suspension by -O3. The actual
    # exception objects must have stable addresses for the lifetime of the
    # fiber. Keep FTLC's ordinary TLS fallback for the owner and other threads.
    x64 = src/"arch/x64/codegen.cpp"
    change(x64,"    bool has_tls_ = false;","    bool has_tls_ = false;\n    int rutis_frame_ = -1;")
    change(x64, """                a_.rm({0x8B}, d, tcb_self, true, false, tcb_prefix);
                a_.rr({0x81}, 0, d, true);
                out_.abs.push_back({u32(a_.here()), i32(i->imm), 0, false, true});
                a_.u32le(0);""", """
                auto address=[&](i32 global) {
                    a_.rm({0x8B}, d, tcb_self, true, false, tcb_prefix);
                    a_.rr({0x81}, 0, d, true);
                    out_.abs.push_back({u32(a_.here()), global, 0, false, true});
                    a_.u32le(0);
                };
                const auto& name=mod_.globals[i->imm].name;
                static constexpr const char* slots[]={"__ftl_exc_active","__ftl_exc_obj","__ftl_exc_type",
                    "__ftl_exc_hobj","__ftl_exc_htype","__ftl_exc_parked"};
                if (name.starts_with("__ftl_exc_")) {
                    if (rutis_frame_<0)
                        for (usize k=0;k<mod_.globals.size();++k)
                            if (mod_.globals[k].name=="__ftl_rutis_frame" && mod_.globals[k].tls) {
                                rutis_frame_=i32(k);
                                break;
                            }
                    for (int k=0;rutis_frame_>=0 && k<6;++k) if (name==slots[k]) {
                        address(rutis_frame_);
                        a_.mov_rm(d,Mem{d},true);
                        a_.test_rr(d,d,true);
                        auto fallback=a_.jcc(CE);
                        if (k) a_.alu_ri(Alu::Add,d,8*k,true);
                        auto done=a_.jmp();
                        a_.patch32(fallback,u32(a_.pos()-fallback-4));
                        address(i32(i->imm));
                        a_.patch32(done,u32(a_.pos()-done-4));
                        return finish(i,d);
                    }
                }
                address(i32(i->imm));""")
    # Mark only definitions from explicitly selected compute units. Keep the
    # range on the function, not a scan for byte patterns in a finished PE.
    change(src/"ir/ir.h", "    u32 decl_line = 0;",
           "    u32 decl_line = 0;\n    bool rutis_compute = false;\n    u32 rutis_bytes = 0;")
    change(src/"ir/lower.cpp", "        f->user_body = src->user_def;", r"""
        f->user_body = src->user_def;
        if (const char* selected = std::getenv("RUTIS_FTLC_COMPUTE"); selected && !src->runtime) {
            const char* file=nullptr;
            u32 line=0;
            if (diag_line_file((src->def_loc.line ? src->def_loc : src->loc).line,&file,&line) && file) {
                String path(file);
                for (auto& c:path) if (c=='\\') c='/';
                f->rutis_compute = StringView(selected).contains(";"+path+";");
                if (f->rutis_compute && !f->always_inline) f->attrs |= FnAttr::NoInline;
            }
        }""")
    change(src/"arch/x64/codegen.cpp", "void Executable::take(IR::Function& f) {", """
void Executable::take(IR::Function& f) {
    if (f.rutis_compute) {
        if (f.avx512_target || f.calls_setjmp || f.blocks.empty()) f.rutis_compute=false;
        for (auto* block:f.blocks)
            for (auto* i:block->insts)
                if (i->op==Op::Call || (i->op==Op::Syscall && !is_asm(i,AsmOp::AtomicLoad)))
                    f.rutis_compute=false;
        if (std::getenv("RUTIS_FTLC_AUDIT")) std::fprintf(stderr,"rutis leaf %s eligible=%d\\n",f.name.c_str(),int(f.rutis_compute));
    }""")
    change(src/"arch/x64/codegen.cpp", "        img.append(f, code_of(f));", """
        auto& machine=code_of(f);
        if (f->rutis_compute && machine.calls.empty() && machine.asm_calls.empty())
            f->rutis_bytes=u32(machine.a.code.size()-machine.entry);
        img.append(f,machine);""")
    change(src/"os/linux/elf.cpp", "    if (img.debug) debug = dwarf_sections(img, image_base + text_off, m, glob_addr);", """
    for (usize i=0;i<m.globals.size();++i) {
        const auto& g=m.globals[i];
        if (!glob_live[i] || g.name!="__ftl_rutis_pc" || g.zero || g.size!=513*8) continue;
        u64 table[513]={};
        for (const auto* f:m.funcs) {
            if (!f->rutis_bytes || f->text_pos<0) continue;
            bool shared=false;
            for (const auto* other:m.funcs)
                if (other!=f && other->text_pos==f->text_pos) shared=true;
            if (shared) continue;
            if (table[0]>=256) fatal("too many Rutis compute leaves");
            u64 pc=image_base+text_off+u64(f->text_pos);
            usize k=usize(table[0]++)*2;
            table[k+1]=pc;
            table[k+2]=pc+f->rutis_bytes;
            if (std::getenv("RUTIS_FTLC_AUDIT"))
                std::fprintf(stderr,"rutis async %s %u bytes\\n",f->name.c_str(),f->rutis_bytes);
        }
        std::memcpy(image_at(glob_addr[i]),table,sizeof(table));
        if (!table[0] && std::getenv("RUTIS_FTLC_COMPUTE")) fatal("no interruptible Rutis compute leaves");
    }
    if (img.debug) debug = dwarf_sections(img, image_base + text_off, m, glob_addr);""")
    # Reuse FTLC's own full register trampoline. The scheduler never queues
    # a signal, retries a busy worker or interrupts an arbitrary DLL frame.
    w = src/"rt/os/windows.c"
    change(w, "__attribute__((noinline)) long __ftl_host_interrupt(long) { return __ftl_win_deliver(); }",
           (HERE/"interrupt.inc").read_text(encoding="utf8"))
    change(w, "static void __ftl_win_poke(unsigned tid) {",
           "static void __ftl_win_interrupt(unsigned tid, int* request) {")
    change(w, "!done && i < 100; i++", "!done && i < (request ? 1 : 100); i++")
    change(w, "&& __ftl_win_ours(c[31])", "&& __ftl_win_ours(c[31]) && (!request || __ftl_rutis_allowed(c[31]))")
    change(w, "done = __k32_SetThreadContext(h, c);", """done = __k32_SetThreadContext(h, c);
      if (done && request) __FTL_XCHG4(request, 1);""")
    change(w, "if (!done) __k32_Sleep(1);", "if (!done && !request) __k32_Sleep(1);")
    change(w, "static void __ftl_win_arrive(int sig) {", """
static void __ftl_win_poke(unsigned tid) { __ftl_win_interrupt(tid, 0); }
void __ftl_rutis_request(void* token) {
  struct __ftl_rutis_worker* w = token;
  if (__ftl_rutis_pc[0] && w && !__FTL_LOAD4(&w->pending)) __ftl_win_interrupt(w->tid, &w->pending);
}
static void __ftl_win_arrive(int sig) {""")
    change(w, "if (__builtin_ftl_written(__ftl_win_caught) && never == -1)", "if (never == -1)")
    for duration in ("__ftl_dur_ns(d)", "__ftl_until_ns(t)"):
        change(src/"rt/prelude/threads.hpp", f"{{ __ftl_sleep_ns({duration}); }}",
               f"{{ long ns={duration}; if (!__ftl_rutis_sleep(ns)) __ftl_sleep_ns(ns); }}")
    change(src/"rt/prelude/threads.hpp", """  void lock() { __ftl_mutex_lock(&__s); }
  bool try_lock() { return __ftl_mutex_trylock(&__s); }
  void unlock() { __ftl_mutex_unlock(&__s); }""", """  void lock() {
    while (!__ftl_mutex_trylock(&__s)) {
      if (!__ftl_rutis_gate(0)) { __ftl_mutex_lock(&__s); break; }
    }
    __ftl_rutis_gate(1);
  }
  bool try_lock() {
    if (!__ftl_mutex_trylock(&__s)) return false;
    __ftl_rutis_gate(1);
    return true;
  }
  void unlock() { __ftl_mutex_unlock(&__s); __ftl_rutis_gate(-1); }""")
