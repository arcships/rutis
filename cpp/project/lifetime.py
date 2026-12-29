"""Keep compiler-wide identities separate from replaceable body storage."""


def patch_lifetime(src, change, engine):
    # Arena::make records destructors for non-trivial types. Body allocations
    # must never include canonical declarations, interned types or symbols.
    change(src/"support/common.h","Arena& arena();", """Arena& arena();
#ifdef RUTIS_ENGINE
inline thread_local Arena* project_storage=nullptr;
inline Arena& body_storage() { return project_storage ? *project_storage : arena(); }
#else
inline Arena& body_storage() { return arena(); }
#endif""")
    change(src/"support/common.h","    void clear_session() {", """    bool owns(const void* ptr) const {
        auto addr=reinterpret_cast<usize>(ptr);
        for (const auto& c:chunks_) if (addr-reinterpret_cast<usize>(c.first)<c.second) return true;
        return false;
    }
    void trim_storage() { Vec<Cleanup>().swap(owned_); }
    usize storage_bytes() const {
        usize total=0;
        for (const auto& c:chunks_) total+=c.second;
        return total-(end_-cur_);
    }
    void clear_session() {""")
    ast="front/ast.h"
    change(src/ast,"inline void* ast_alloc(usize size, usize align) {",
           """inline void* ast_alloc(usize size, usize align) {
#ifdef RUTIS_ENGINE
    if (project_storage) return project_storage->alloc(size,align);
#endif""")
    for file, line in (
        (ast, "        list = arena().make<Vec<Expr*>>(std::move(v));"),
        ("front/types.cpp", "Vec<Expr*>* Expr::copy_list(const Vec<Expr*>& v) { return arena().make<Vec<Expr*>>(v); }"),
        ("front/types.cpp", "    return *(list = arena().make<Vec<Expr*>>());"),
        ("front/types.cpp", "    return *(items = arena().make<Vec<Stmt*>>());"),
        ("front/sema_overload.cpp", "    Var* v = arena().make<Var>();"),
        ("ir/lower.cpp", "        Function* irf = arena().make<Function>();"),
    ):
        change(src/file,line,line.replace("arena()","body_storage()"))
    for file, line in (
        ("front/sema_overload.cpp", "AdlSet& fresh = *arena().make<AdlSet>();"),
        ("front/sema_consteval.cpp", "fold_ev_ = arena().make<ConstEval>"),
        ("front/parse_exprs.cpp", "arena().make<Expr>(*r)"),
        ("front/parse_exprs.cpp", "arena().make<Expr>(*v)"),
    ):
        change(src/file,line,line.replace("arena()","body_storage()"))
    # Reference and array temporaries have no canonical identity. Pointer and
    # cv caches on existing types continue to use session storage.
    engine("front/types.cpp", "    Type* t = arena().make<Type>();", """    Type* t = (k==TypeKind::Ref || k==TypeKind::Array ? body_storage() : arena()).make<Type>();""")
    # Derived pointers and cv variants of a local array may only be
    # interned with that array. Never put body keys in global type maps.
    types="front/types.cpp"
    engine(types,"    Type* t = basic(TypeKind::Ptr, target_ptr_size);", """    Type* t;
    if (project_storage && project_storage->owns(base)) {
        t=body_storage().make<Type>();
        t->kind=TypeKind::Ptr;
        t->size=t->align=target_ptr_size;
    } else t=basic(TypeKind::Ptr,target_ptr_size);""")
    engine(types,"    Type* q = arena().make<Type>();",
           "    Type* q = (project_storage && project_storage->owns(u) ? body_storage() : arena()).make<Type>();")
    engine(types,"        Type* a = arena().make<Type>();","        Type* a = body_storage().make<Type>();")
    engine(types,"        open_arrays().push_back(a);", """    {
        if (project_storage) throw std::runtime_error("incomplete-array");
        open_arrays().push_back(a);
    }""")
    engine(types,"    Type*& t = made[elem];", """    if (project_storage && project_storage->owns(elem))
        throw std::runtime_error("local-vector-type");
    Type*& t = made[elem];""")
    # The embedded worker shares the immutable program view. Each fragment
    # gets private parser lookup caches, including all maps keyed by AST nodes.
    engine(ast, "    Unique<Plugin::Program> view;", "    Shared<Plugin::Program> view;")
    change(src/"front/parser_impl.h","    Type* struct_spec();", """    Type* struct_spec();
#ifdef RUTIS_ENGINE
    struct LocalType { Type* ty; usize begin,end; };
    Vec<LocalType> project_locals;
    struct StaticBinding {
        Func* owner;
        u32 name;
        usize from,semi;
        Var* object;
        Var* guard;
    };
    Vec<StaticBinding> project_statics;
    usize local_cursor=0,static_cursor=0;
    void project_match(usize first,usize end,usize replacement);
    Pair<Var*,Var*> reuse_static(u32 name,Type* ty,usize from);
    Type* reuse_local(usize begin,u32 name);
#endif""")
    change(src/"front/parse_decls.cpp", "        class_body(st, name);", """        class_body(st, name);
#ifdef RUTIS_ENGINE
        if (!project_fragment && fn_ && !anon && st->sd->local_fn==fn_)
            project_locals.push_back({st,name_pos-1,pos_});
#endif""")
    line="        if (!anon && fn_ && depth() > 0) block_tags_.push_back({depth(), key, slot});"
    change(src/"front/parse_decls.cpp",line,line+"""
#ifdef RUTIS_ENGINE
        if (project_fragment && fn_ && depth() && is(Tok::LBrace)) {
            if (anon || nest || name_pos+1!=pos_) throw std::runtime_error("local-declaration");
            slot=reuse_local(name_pos-1,name);
            declare(name,EntryKind::Type,slot,0,loc);
            return slot;
        }
#endif""")
    line="    Pair<Var*, Var*>* fs = field_static();"
    change(src/"front/sema_classes.cpp",line+"\n    Var* g = fs && fs->first ? fs->first : new_global(uname, ty);",line+"""
#ifdef RUTIS_ENGINE
    Pair<Var*,Var*> saved;
    if (project_fragment) {
        if (fs || tls || ds.is_auto || !is(Tok::Semi)) throw std::runtime_error("static-initializer");
        saved=reuse_static(name,ty,ds.from);
        fs=&saved;
    }
#endif
    Var* g = fs && fs->first ? fs->first : new_global(uname, ty);""")
    line="    if (fs) *fs = {g, guard}, g->relocs.clear();"
    change(src/"front/sema_classes.cpp",line,line+"""
#ifdef RUTIS_ENGINE
    if (!project_fragment && !fs && !tls && fn_ && is(Tok::Semi))
        project_statics.push_back({fn_,name,ds.from,pos_,g,guard});
#endif""")
    # Constraint probing synthesizes a one-argument overload sink. Neither
    # the temporary function nor its signature is a program declaration.
    signature="Type* func(Type* ret, Vec<Type*> params, bool variadic)"
    change(src/types,signature+" {\n    Type* t = basic(TypeKind::Func, 0);",
           """static Type* init_function(Type* t, Type* ret, Vec<Type*> params, bool variadic) {
    t->kind=TypeKind::Func;""")
    change(src/types,"String signature(const Func* f, bool shown) {",signature+""" {
    return init_function(basic(TypeKind::Func,0),ret,std::move(params),variadic);
}

String signature(const Func* f, bool shown) {""")
    templates=src/"front/sema_templates.cpp"
    change(templates,"    Func* sink = arena().make<Func>();",
           "    Func* sink = body_storage().make<Func>();")
    engine("front/sema_templates.cpp","    sink->ty = func(void_type, {p}, false);",
           "    sink->ty = Types::init_function(body_storage().make<Type>(),void_type,{p},false);")
    for signature in ("ntv_type(i64 v, Type* vty, u8 vph)", "make_pack(Vec<Type*> elems)"):
        marker="Type* Parser::"+signature+" {\n    Type* t = arena().make<Type>();"
        change(src/"front/sema_templates.cpp",marker,marker.replace("arena()","body_storage()"))
