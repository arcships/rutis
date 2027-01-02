"""Source hooks for the embedded FTLC front end. The standalone compiler
keeps the original parser lifetime, lowering and whole-program passes."""


def patch(src, change):
    def engine(file, cold, hot):
        change(src/file, cold, f"#ifdef RUTIS_ENGINE\n{hot}\n#else\n{cold}\n#endif")

    from lifetime import patch_lifetime
    patch_lifetime(src,change,engine)
    parser = "front/parser.cpp"
    driver = "driver/main.cpp"
    lower = "ir/lower.cpp"
    change(src/"front/parser_impl.h", "    Program run();", '''    Program run();
#ifdef RUTIS_ENGINE
    struct UnitScope {
        usize size;
        Vec<Pair<u32,Vec<Entry>>> declarations;
        Vec<NsInfo> spaces;
        usize start;
        bool std_names;
        Vec<usize> std_at;
    };
    // Many units see the same library symbols. Keep one baseline table
    // plus only stacks that differ for a particular translation unit.
    Shared<Vec<Vec<Entry>>> base_scope=std::make_shared<Vec<Vec<Entry>>>();
    Shared<Vec<UnitScope>> project_scopes=std::make_shared<Vec<UnitScope>>();
    void save_project_scope() {
        if (project_scopes->empty()) *base_scope=table_;
        UnitScope local{table_.size(),{},nss_,tu_start_,using_std_,using_std_at_};
        auto same=[](const Entry& a,const Entry& b) {
            return a.kind==b.kind && a.rt==b.rt && a.member==b.member && a.in_std==b.in_std
                && a.depth==b.depth && a.p==b.p && a.value==b.value && a.ns==b.ns && a.seq==b.seq;
        };
        for (u32 i=0;i<table_.size();++i) {
            const auto& stack=table_[i];
            if (i<base_scope->size()) {
                const auto& base=(*base_scope)[i];
                if (base.size()==stack.size() && std::equal(base.begin(),base.end(),stack.begin(),same)) continue;
            } else if (stack.empty()) continue;
            local.declarations.push_back({i,stack});
        }
        project_scopes->push_back(std::move(local));
    }
    usize token_count() const {return toks_.size();}
    void trim_tokens(usize n) {toks_.resize(n);}
    Program& project_program() { return prog_; }
    // parse_fragment replaces all three tables. Avoid cloning thousands
    // of stacks just to overwrite them. Keep capacity, never lookup hits.
    Unique<Parser> fork_fragment() {
        auto table=std::move(table_);
        auto spaces=std::move(nss_);
        auto memo=std::move(lk_memo_);
        auto p=std::make_unique<Parser>(*this);
        p->table_=std::move(table);
        p->nss_=std::move(spaces);
        p->lk_memo_=std::move(memo);
        p->lk_memo_.clear();
        return p;
    }
    void recycle_fragment(Parser& p) {
        for (auto& stack:p.table_) stack.clear();
        p.lk_memo_.clear();
        table_=std::move(p.table_);
        nss_=std::move(p.nss_);
        lk_memo_=std::move(p.lk_memo_);
    }
    Func* parse_fragment(Func*,const Func*,usize,usize,u32,StringView,StringView);
#endif''')
    change(src/parser, "    forget_all_lookups();\n    unit_usings_end();", '''#ifdef RUTIS_ENGINE
    save_project_scope();
#endif
    forget_all_lookups();
    unit_usings_end();''')
    change(src/parser, "    return std::move(prog_);", '''#ifdef RUTIS_ENGINE
    save_project_scope();
#endif
    return std::move(prog_);''')
    change(src/parser, "Program parse(LexResult& lx, usize user_start, bool cxx) {", '''#ifdef RUTIS_ENGINE
static Parser* project_parser;
#endif
Program parse(LexResult& lx, usize user_start, bool cxx) {''')
    engine(parser, "    Program prog = skip_teardown ? (new Parser(lx, user_start, cxx))->run() : Parser(lx, user_start, cxx).run();",
           '''    project_parser=arena().make<Parser>(lx,user_start,cxx);
    Program prog=project_parser->run();''')
    # Keep source storage, interning tables and arena-backed declaration
    # identities alive until the worker abandons this snapshot.
    for line in ("    Vec<Token>().swap(lx.tokens);",
                 "    lx.user_raw_owner.reset(), lx.user_raw = nullptr, lx.user_raw_n = 0;",
                 "    if (undefined_uses.empty()) release_ast();", "        release_ast();"):
        engine(driver, line, "")
    change(src/driver, "    diag_summary();\n    if (skip_teardown && !cache_session", '''    diag_summary();
#ifdef RUTIS_ENGINE
    project_parser->project_program()=std::move(prog);
    project_park(project_parser->project_program(),mod,lo,co);
#endif
    if (skip_teardown && !cache_session''')
    engine(lower, "        mod.strings = std::move(*prog.strings);", "        mod.strings = *prog.strings;")
    engine(lower, "            gl.data = std::move(g->data);", "            gl.data = g->data;")
    change(src/lower, "    static Module run(Program& prog, const LowerOptions& opts) {", '''#ifdef RUTIS_ENGINE
    static Function* project_lower(Program& prog,const LowerOptions& opts,Module& mod,Func* src) {
        LowerShared sh{prog,opts};
        LoweredRefs refs;
        Lowerer l(sh,refs);
        sh.mod=std::move(mod);
        auto* f=l.make_ir_function(src);
        l.lower_func(src,f);
        mod=std::move(sh.mod);
        if (!sh.node.empty() || !refs.undefined.empty())
            throw std::runtime_error("new-dependency");
        for (i32 i:refs.strings) mod.string_used.at(i)=true;
        return f;
    }
#endif
    static Module run(Program& prog, const LowerOptions& opts) {''')
    change(src/"support/common.h", "inline Vec<String> project_exceptions;",
           "inline Vec<String> project_exceptions;\ninline bool project_fragment=false;")
    change(src/"support/common.h", "inline bool project_fragment=false;", """inline bool project_fragment=false;
#ifdef RUTIS_ENGINE
inline UnorderedSet<u32> project_macros;
inline usize project_parsed=0, project_lowered=0;
inline usize project_released=0, project_regions=0, project_ast=0;
#endif""")
    change(src/"front/preprocess.cpp", "    void note_macro(u32 sym) {", """    void note_macro(u32 sym) {
#ifdef RUTIS_ENGINE
        project_macros.insert(sym);
#endif""")
    change(src/"front/lexer.cpp", "        if (lazy_bodies) out.lazy_macros = pp.table;", """#ifdef RUTIS_ENGINE
        for (auto& [sym,m]:pp.table->map) project_macros.insert(sym);
        for (auto& entry:pp.table->lazy) project_macros.insert(entry.sym);
#endif
        if (lazy_bodies) out.lazy_macros = pp.table;""")
    # Never print an error against the previous complete source line map.
    # Retry with the full driver for accurate diagnostics and warnings.
    report = "void report(bool is_error, const char* flag, SrcLoc loc, String msg, int tag = -1) {"
    change(src/"support/diag.cpp", report, report+"""
#ifdef RUTIS_ENGINE
    if (project_fragment) throw std::runtime_error("fragment-diagnostic");
#endif""")
    for file, entry, counter in (("front/parse_decls.cpp", "Stmt* Parser::function_block(u32 fn_depth) {", "parsed"),
                                 (lower, "    void lower_func(Func* src, Function* f) {", "lowered")):
        change(src/file, entry, entry+f"\n#ifdef RUTIS_ENGINE\n        ++project_{counter};\n#endif")
    change(src/lower, "        std::atomic_ref<void*> slot(f->lower_node);", """#ifdef RUTIS_ENGINE
        if (project_fragment && src_ && src_->lower_node && f->lower_node==src_->lower_node) return f_;
#endif
        std::atomic_ref<void*> slot(f->lower_node);""")
    # FTLC -O0 splices short runtime functions into callers. A recompiled
    # body needs those symbols to exist in the host too. Keep project calls
    # out of line in BOTH catalog generation and the initial semantic pass.
    change(src/"ir/inline.cpp", "            if (vector_only) {\n                bool any_vector = false, any_forced = false;", '''            if (vector_only && f->decl_line) {
                const char* path=nullptr;
                u32 row=0;
                diag_line_file(f->decl_line,&path,&row);
                StringView file=path?path:"";
                if (file.contains("cpp/src/") || file.contains("cpp/include/")) return;
            }
            if (vector_only) {
                bool any_vector = false, any_forced = false;''')
    # Instructions and blocks die once the code has been linked. Function
    # symbols and ABI metadata live in the regular session arena.
    change(src/"ir/ir.h", "struct GlobalUses {", """#ifdef RUTIS_ENGINE
inline thread_local Arena project_ir;
inline Arena& body_arena() { return project_ir; }
#else
inline Arena& body_arena() { return arena(); }
#endif
struct GlobalUses {""")
    for tail in ("i->op = op;\n        i->ty = ty;\n        i->id = next_id++;\n        may_rem",
                 "i->op = op;\n        i->ty = ty;\n        i->id = next_id++;\n        return i;"):
        change(src/"ir/ir.h", "arena().make<Inst>();\n        "+tail,
               "body_arena().make<Inst>();\n        "+tail)
    change(src/"ir/ir.h", "arena().make<Block>()", "body_arena().make<Block>()")
    # Keep the global escape summaries, not pointers to load instructions.
    change(src/"ir/ir.h", "    GlobalUses global_uses;", """    GlobalUses global_uses;
#ifdef RUTIS_ENGINE
    Vec<u32> project_escaped, project_taken;
    Vec<i32> project_globals;
#endif""")
    change(src/"ir/constants.cpp", "        Block* b = nullptr;\n        usize ki = 0;", """#ifdef RUTIS_ENGINE
        f.project_escaped=f.global_uses.escaped;
        f.project_taken=f.global_uses.taken_in;
#endif
        Block* b = nullptr;
        usize ki = 0;""")
    # FTLC can materialize more than one Var for the same TU declaration
    # (notably internal-linkage globals). Pin to the exact slot observed
    # in this function. Refuse ambiguous resolutions instead of using names.
    change(src/lower,"    Inst* var_addr(const Var* v) {", """    Inst* var_addr(const Var* v) {
#ifdef RUTIS_ENGINE
        if (v->global && v->id>=0 && usize(v->id)<prog_.globals.size()) {
            if (!project_fragment) {
                if (!contains(f_->project_globals,v->id)) f_->project_globals.push_back(v->id);
            } else if (v->loc.line && src_->lower_node) {
                const auto& ids=LowerShared::node_of(src_).irf->project_globals;
                if (contains(ids,v->id)) return global_addr(v->id);
                const Var* found=nullptr;
                for (i32 index:ids) {
                    auto* old=prog_.globals.at(index);
                    if (old->name!=v->name || old->loc.line!=v->loc.line || old->loc.col!=v->loc.col ||
                        old->ty!=v->ty || old->tls!=v->tls || old->cv!=v->cv) continue;
                    if (found) throw std::runtime_error("ambiguous-global");
                    found=old;
                }
                if (found) return global_addr(found->id);
            }
        }
#endif""")
    # Preserve whole-program global-write facts. A new escape or address
    # dependency can invalidate another function's constant folding.
    change(src/"ir/constants.cpp", "void fold_unwritten_globals(Module& m) {", '''void fold_unwritten_globals(Module& m) {
#ifdef RUTIS_ENGINE
    if (project_fragment) {
        Function& f=*m.funcs.at(0);
        fold_unwritten_loads(m,f);
        f.global_uses={};
        resolve_local_constants(m);
        return;
    }
#endif''')
    # Keep the O0 local passes but skip global reachability and inlining.
    for file, line, replacement in (
        ("ir/pipeline.cpp", "    bool coroutines = split_coroutines(m, level);",
         "    bool coroutines = !project_fragment && split_coroutines(m, level);"),
        ("ir/pipeline.cpp", "        if (coroutines || contains(folded, u8{1})) {",
         "        if (!project_fragment && (coroutines || contains(folded, u8{1}))) {"),
        ("ir/pipeline.cpp", "        bool inlined = inline_calls(m, true, &scan);",
         "        bool inlined = !project_fragment && inline_calls(m, true, &scan);"),
        ("arch/x64/codegen.cpp", "    s_->img.link.tcb = add_tcb_global(m);",
         "    if (!project_fragment) s_->img.link.tcb = add_tcb_global(m);"),
    ):
        engine(file, line, replacement)
