// FTLC front end extension. Paths are supplied by the compiler driver.
Stmt* Parser::rutis_poll(SrcLoc loc) {
    if (!fn_ || !cxx() || in_runtime() || fn_->constexpr_kind>=2 || unevaluated()) return nullptr;
    const char* selected = std::getenv("RUTIS_FTLC_SOURCES");
    if (!selected || !*selected) return nullptr;
    const char* file=nullptr;
    u32 line=0;
    if (!diag_line_file(loc.line,&file,&line) || !file) return nullptr;
    String path(file);
    for (auto& c:path) if (c=='\\') c='/';
    if (std::getenv("RUTIS_FTLC_DEBUG")) std::fprintf(stderr,"considering %s:%u (%s)\n", file, line, selected);
    if (!StringView(selected).contains(";"+path+";")) return nullptr;
    const bool unwind = !fn_->is_noexcept && !fn_->strict_noexcept && std::getenv("RUTIS_FTLC_UNWIND");
    const auto hook = interner().intern(unwind ? "rutis_ftlc_poll_cancel" : "rutis_ftlc_poll");
    for (Func* f : prog_.funcs) {
        if (f->name!=hook || !f->extern_c || !f->ty->params.empty()) continue;
        if (std::getenv("RUTIS_FTLC_AUDIT"))
            std::fprintf(stderr,"rutis poll %s:%u %s\n",file,line,unwind ? "unwind" : "schedule");
        return expr_stmt(call(f,{},loc),loc);
    }
    fatal(loc,"missing Rutis fiber runtime");
}
