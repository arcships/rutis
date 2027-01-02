// FTLC unity build, inside the same translation unit as Parser.
namespace Ftl {
namespace Backend { struct CodegenOptions; }
using ParkFn=void(*)(Program&,IR::Module&,const IR::LowerOptions&,const Backend::CodegenOptions&);
inline ParkFn project_park=nullptr;
namespace {
#include "fragment_scope.inc"
Func* Parser::parse_fragment(Func* f,const Func* previous,usize unit,usize start,u32 sequence,StringView source,StringView baseline) {
    const auto& scope=project_scopes->at(unit);
    forget_all_lookups();
    table_=*base_scope;
    table_.resize(scope.size);
    for (const auto& [key,entries]:scope.declarations) table_[key]=entries;
    nss_=scope.spaces;
    fold_ev_=nullptr;
    tu_count_=unit;
    tu_start_=scope.start;
    using_std_=scope.std_names;
    using_std_at_=scope.std_at;
    install_diag_context();
    auto funcs=prog_.funcs.size(), globals=prog_.globals.size(), exceptions=project_exceptions.size();
    auto queue=lazy_queue_.size();
    Vec<Token> raw;
    String filtered;
    if (!baseline.empty() || source.contains('#')) {
        filtered=String(source);
        replay_conditionals(filtered,baseline,toks_,start);
        source=filtered;
    }
    lex_source(source.data(),source.data()+source.size(),toks_.at(start).loc(),lx_,raw);
    if (raw.empty() || raw.front().kind!=Tok::LBrace || raw.back().kind!=Tok::RBrace)
        throw std::runtime_error("fragment-range");
    int depth=0;
    for (usize k=0;k<raw.size();++k) {
        const auto& t=raw[k];
        if (t.kind==Tok::Ident && t.sym<table_.size()) {
            // A TU snapshot also contains declarations *after* this body.
            // Defer to the complete parser if lookup might see one of them.
            for (auto& entry:table_[t.sym])
                if (!entry.depth && !entry.rt && !entry.member && entry.seq>sequence)
                    throw std::runtime_error("later-declaration");
        }
        if (t.kind==Tok::LBrace) ++depth;
        if (t.kind==Tok::RBrace && !--depth && k+1<raw.size()) throw std::runtime_error("multiple-bodies");
        if (t.kind==Tok::Hash ||
            (t.kind==Tok::Ident && (Preprocessor::is_predefined(t.sym) || project_macros.contains(t.sym))))
            throw std::runtime_error("preprocessing");
    }
    if (depth) throw std::runtime_error("unbalanced");
    Token eof=raw.back();
    eof.kind=Tok::Eof;
    raw.push_back(eof);
    finish_tokens(raw,lx_,0,true);
    for (const auto& t:raw) {
        if (t.kind!=Tok::Ident) continue;
        auto word=interner().name(t.sym);
        for (auto excluded:{"thread_local","co_return","co_yield","co_await","constexpr","consteval","asm",
                            "__asm__","__asm","__attribute__","__declspec","_Pragma"})
            if (word==excluded) throw std::runtime_error("complex-token");
    }
    auto at=toks_.size();
    toks_.insert(toks_.end(),raw.begin(),raw.end());
    toks_.insert(toks_.end(),4,eof);
    auto* next=body_storage().make<Func>(*f);
    next->body=nullptr;
    next->exc_first=0;
    next->locals.clear();
    Vec<Var*> params;
    for (auto* p:f->params) params.push_back(body_storage().make<Var>(*p));
    next->lazy=body_storage().make<LazyBody>(at,std::move(params));
    next->use_pos=u32(start);
    parse_lazy(next);
    for (;local_cursor<project_locals.size();++local_cursor)
        if (project_locals[local_cursor].ty->sd->local_fn->lower_node==f->lower_node)
            throw std::runtime_error("removed-local-type");
    for (;static_cursor<project_statics.size();++static_cursor)
        if (project_statics[static_cursor].owner->lower_node==f->lower_node)
            throw std::runtime_error("removed-static");
    if (diag_errors() || next->body_errors || !next->body)
        throw std::runtime_error("fragment-diagnostics");
    if (project_parsed!=1 || funcs!=prog_.funcs.size() || globals!=prog_.globals.size() || exceptions!=project_exceptions.size()
        || lazy_queue_.size()!=queue || next->ty!=f->ty || next->may_throw!=f->may_throw)
        throw std::runtime_error("changed-declarations");
    // Changes to the exception summary can require rechecking callers.
    // Only reuse the existing calling convention for an unchanged summary.
    auto effects=[](Stmt* body) {
        Vec<Func*> calls;
        Vec<TryCalls> handlers;
        collect_calls(body,calls,ThrowFilter{},&handlers);
        auto flags=[](const Vec<Func*>& targets) {
            unsigned bits=0;
            for (auto* t:targets) bits|=unsigned(t->may_throw) | (unsigned(t->exc_checks)<<1);
            return bits;
        };
        Vec<unsigned> summary={flags(calls)};
        for (const auto& t:handlers) {
            summary.push_back(flags(t.cond));
            summary.push_back(flags(t.handlers));
        }
        return summary;
    };
    if (effects(previous->body)!=effects(next->body)) throw std::runtime_error("exception-effects");
    diag_ctx={};
    Types::struct_display=nullptr;
    Types::enum_display=nullptr;
    return next;
}
}
}
