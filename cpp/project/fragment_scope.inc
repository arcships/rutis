// Preserve original preprocessing decisions for simple, unchanged conditional
// groups. Never evaluate a condition without its translation-unit environment.
struct Conditional {
    usize first, last, begin, end, alternate;
};
Vec<Conditional> conditional_groups(StringView text) {
    Vec<Conditional> groups;
    bool inside=false;
    usize line=0;
    for (usize at=0;at<text.size();++line) {
        usize end=text.find('\n',at);
        if (end==StringView::npos) end=text.size();
        StringView row=text.substr(at,end-at);
        auto hash=row.find('#');
        if (hash!=StringView::npos) {
            if (hash!=row.find_first_not_of(" \t") || row.ends_with('\\'))
                throw std::runtime_error("preprocessing");
            row.remove_prefix(hash+1);
            auto word=row.find_first_not_of(" \t");
            if (word==StringView::npos) throw std::runtime_error("preprocessing");
            row.remove_prefix(word);
            auto kind=row.substr(0,row.find_first_of(" \t("));
            if (!inside && (kind=="ifdef" || kind=="ifndef" || kind=="if")) {
                inside=true;
                groups.push_back({line,0,at,0,SIZE_MAX});
            } else if (inside && kind=="else" && groups.back().alternate==SIZE_MAX) {
                groups.back().alternate=line;
            } else if (inside && kind=="endif") {
                inside=false;
                groups.back().end=end;
                groups.back().last=line;
            } else throw std::runtime_error("preprocessing");
        }
        at=end+1;
    }
    if (inside) throw std::runtime_error("preprocessing");
    return groups;
}
void replay_conditionals(String& text,StringView baseline,const Vec<Token>& tokens,usize start) {
    auto old=conditional_groups(baseline);
    auto now=conditional_groups(text);
    if (old.size()!=now.size() || old.empty()) throw std::runtime_error("changed-directive");
    for (usize i=0;i<old.size();++i) {
        auto a=old[i], b=now[i];
        if (baseline.substr(a.begin,a.end-a.begin)!=StringView(text).substr(b.begin,b.end-b.begin))
            throw std::runtime_error("changed-directive");
        bool yes=false,no=false;
        usize base=tokens[start].line;
        for (usize k=start;k<tokens.size() && tokens[k].line<base+a.last;++k) {
            auto line=tokens[k].line;
            if (line<=base+a.first) continue;
            if (line-base<a.alternate) yes=true;
            else no=true;
        }
        if (yes && no) throw std::runtime_error("conditional-location");
        usize line=b.first;
        for (usize k=b.begin;k<b.end;++k) {
            if (text[k]=='\n') {++line; continue;}
            if (line==b.first || line==b.last || line==b.alternate || !(line<b.alternate ? yes : no))
                text[k]=' ';
        }
    }
}

void Parser::project_match(usize first,usize end,usize replacement) {
    if (end<=first || end>toks_.size() || replacement>=toks_.size() || end-first>toks_.size()-replacement)
        throw std::runtime_error("local-declaration");
    for (usize j=first;j<end;++j) {
        const auto& a=toks_[j];
        const auto& b=toks_[replacement+(j-first)];
        if (a.kind!=b.kind || a.suffix!=b.suffix ||
            (a.kind==Tok::Ident && a.sym!=b.sym) ||
            (a.kind==Tok::StrLit && lx_.strings.at(a.str)!=lx_.strings.at(b.str)) ||
            ((a.kind==Tok::IntLit || a.kind==Tok::FloatLit || a.kind==Tok::CharLit) &&
                std::memcmp(&a.ival,&b.ival,sizeof(i64))))
            throw std::runtime_error("changed-local-declaration");
    }
}

// Bind an unchanged default-initialized object and its once-only guard to
// their original global slots. The parser updates only private Var copies.
Pair<Var*,Var*> Parser::reuse_static(u32 name,Type* ty,usize from) {
    while (static_cursor<project_statics.size()) {
        auto& s=project_statics[static_cursor++];
        if (!fn_->lower_node || s.owner->lower_node!=fn_->lower_node) continue;
        if (s.name!=name || !same_type(s.object->ty,ty) || pos_-from!=s.semi-s.from) break;
        project_match(s.from,s.semi+1,from);
        return {body_storage().make<Var>(*s.object),body_storage().make<Var>(*s.guard)};
    }
    throw std::runtime_error("new-static");
}

// An unchanged local class retains its original type identity and method
// symbols. Rebinding it in the local scope avoids instantiating a second
// destructor. Any change to the definition must go through the full driver.
Type* Parser::reuse_local(usize begin,u32 name) {
    while (local_cursor<project_locals.size()) {
        auto& local=project_locals[local_cursor++];
        auto* sd=local.ty->sd;
        if (!fn_->lower_node || sd->local_fn->lower_node!=fn_->lower_node) continue;
        if (sd->name!=name || local.end<=local.begin || local.end-local.begin>toks_.size()-begin)
            break;
        project_match(local.begin,local.end,begin);
        pos_=begin+local.end-local.begin;
        return local.ty;
    }
    throw std::runtime_error("new-local-type");
}
